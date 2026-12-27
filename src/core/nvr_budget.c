/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvr_budget.c — an NVR's Mode as a trade of decoders for analytics (nvr_budget.h). */
#include "nvr_budget.h"

#include <stdlib.h>

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "models.h"

static const struct {
    const char *key, *name;
    unsigned    w, h;
} k_res[NVR_RES_N] = {
    [NVR_RES_NONE] = { "", "", 0, 0 },
    /* 1080p; 4MP's two shapes (2560x1440, 2688x1520) both in; 5MP's 4:3
     * sensors' 2592x1944 (2560x1920 in it too); 4K UHD; 12MP's 4:3 */
    [NVR_RES_2MP] = { "2mp", "2MP", 1920, 1080 },
    [NVR_RES_4MP] = { "4mp", "4MP", 2688, 1520 },
    [NVR_RES_5MP] = { "5mp", "5MP", 2592, 1944 },
    [NVR_RES_8MP] = { "8mp", "8MP", 3840, 2160 },
    [NVR_RES_12MP] = { "12mp", "12MP", 4000, 3000 },
};

const char *nvr_res_key(nvr_res_t r) { return r >= 0 && r < NVR_RES_N ? k_res[r].key : ""; }
const char *nvr_res_name(nvr_res_t r) { return r >= 0 && r < NVR_RES_N ? k_res[r].name : ""; }
unsigned    nvr_res_w(nvr_res_t r) { return r > 0 && r < NVR_RES_N ? k_res[r].w : 0; }
unsigned    nvr_res_h(nvr_res_t r) { return r > 0 && r < NVR_RES_N ? k_res[r].h : 0; }

nvr_res_t nvr_res_parse(const char *key)
{
    for (int r = 1; key && r < NVR_RES_N; ++r)
        if (!strcasecmp(key, k_res[r].key)) return (nvr_res_t)r;
    return NVR_RES_NONE;
}

int nvr_res_fits(nvr_res_t r, unsigned w, unsigned h)
{
    if (r <= NVR_RES_NONE || r >= NVR_RES_N) return 1;
    return (uint64_t)w * h <= (uint64_t)k_res[r].w * k_res[r].h;
}

static const char *const k_disp_key[] = { "live", "menus", "none" };
/* i18n: the web's lists */
static const char *const k_disp_name[] = { "Live view", "Menus only", "None" };

const char *nvr_disp_key(int d) { return d >= 0 && d <= HAL_DISP_NONE ? k_disp_key[d] : ""; }
const char *nvr_disp_name(int d) { return d >= 0 && d <= HAL_DISP_NONE ? k_disp_name[d] : ""; }

int nvr_disp_parse(const char *key)
{
    for (int d = 0; key && d <= HAL_DISP_NONE; ++d)
        if (!strcasecmp(key, k_disp_key[d])) return d;
    return -1;
}

static const char *const k_kind_key[NVR_KINDS] = { "detection", "plates", "faces", "loitering", "face_search" };
/* i18n: the columns of the Mode page */
static const char *const k_kind_name[NVR_KINDS] = { "Detection", "Plates", "Faces", "Loitering",
                                                    "Face search" };

const char *nvr_kind_key(int k) { return k >= 0 && k < NVR_KINDS ? k_kind_key[k] : ""; }
const char *nvr_kind_name(int k) { return k >= 0 && k < NVR_KINDS ? k_kind_name[k] : ""; }

unsigned nvr_mem_at(const hal_mem_point_t *p, int n, unsigned w, unsigned h)
{
    if (!p || n < 1) return 0;
    double x = (double)w * h;
    int i = 1;
    while (i < n - 1 && x > (double)p[i].w * p[i].h) ++i;
    if (n == 1) {
        double x0 = (double)p[0].w * p[0].h;
        return x0 > 0 ? (unsigned)(p[0].kb * x / x0 + 0.5) : p[0].kb;
    }
    double x0 = (double)p[i - 1].w * p[i - 1].h, x1 = (double)p[i].w * p[i].h;
    double y0 = p[i - 1].kb, y1 = p[i].kb;
    if (x1 <= x0) return (unsigned)y1;
    double y = y0 + (y1 - y0) * (x - x0) / (x1 - x0);
    /* below the first point, a smaller picture never costs more than it
     * nor less than nothing */
    if (x < x0) y = y0 * x / x0;
    return y < 0 ? 0 : (unsigned)(y + 0.5);
}

static uint64_t al(unsigned v, unsigned a) { return ((uint64_t)v + a - 1) / a * a; }

unsigned nvr_dec_cost_kb(const hal_dec_cost_t *c, unsigned w, unsigned h)
{
    if (!c || !w || !h) return 0;
    unsigned a = c->align ? c->align : 16;
    uint64_t p = al(w, a) * al(h, a);
    uint64_t pic = c->pic_den ? p * c->pic_num / c->pic_den : 0;
    uint64_t b = (uint64_t)c->pics * (pic + ((uint64_t)c->pic_kb << 10));
    if (c->copy_den) b += (uint64_t)c->pics * (p * c->copy_num / c->copy_den);
    if (c->bs_steps && c->n_bs_steps > 0) {
        int i = 0;
        while (i < c->n_bs_steps - 1 && (uint64_t)c->bs_steps[i].w * c->bs_steps[i].h < (uint64_t)w * h) ++i;
        b += (uint64_t)c->bs_steps[i].kb << 10;
    } else {
        b += (c->bs_den ? p * c->bs_num / c->bs_den : 0) + ((uint64_t)c->bs_kb << 10);
    }
    b += (uint64_t)c->work_kb << 10;
    if (c->outs) {
        /* NV12 of the picture, no larger than the output asked for */
        unsigned ow = w, oh = h;
        if (c->out_w && c->out_h && (uint64_t)w * h > (uint64_t)c->out_w * c->out_h) ow = c->out_w, oh = c->out_h;
        b += (uint64_t)c->outs * (al(ow, a) * al(oh, a) * 3 / 2);
    }
    return (unsigned)((b + 1023) >> 10);
}

unsigned nvr_dec_once_kb(const hal_dec_cost_t *c, unsigned w, unsigned h)
{
    if (!c || !c->once_den || !w || !h) return 0;
    unsigned a = c->align ? c->align : 16;
    uint64_t kb = (al(w, a) * al(h, a) * c->once_num / c->once_den + 1023) >> 10;
    return kb > c->once_less_kb ? (unsigned)(kb - c->once_less_kb) : 0;
}

/* A main stream's decoder (hal_mem_budget_t's main_pics). */
static unsigned main_cost_kb(const hal_mem_budget_t *b, unsigned w, unsigned h)
{
    hal_dec_cost_t d = b->dec;
    if (b->main_pics) d.pics = b->main_pics;
    return nvr_dec_cost_kb(&d, w, h);
}

static unsigned mb(unsigned kb) { return (kb + 1023) / 1024; }

/* ---- the rates (hal_mem_budget_t's measured limits) ---------------------------------- */

typedef struct {
    unsigned busy_pct, jobs_s, scl_mpx, slots;
} rates_t;

/* One picture of w x h on the engine, microseconds. */
static double pic_us(const hal_mem_budget_t *b, unsigned w, unsigned h)
{
    return b->dec_pic_us + b->dec_mpx_us * ((double)w * h / 1e6);
}

/* What `channels` in a live split (0: none decoded) and `analysed`
 * detection channels ask of the board, a main stream of mw x mh full
 * screen. */
static void rates_of(const hal_mem_budget_t *b, int channels, unsigned mw, unsigned mh, int analysed, rates_t *r)
{
    double grid = channels * HAL_CAM_FPS * pic_us(b, HAL_SUB_W, HAL_SUB_H);
    double main = channels ? HAL_CAM_FPS * pic_us(b, mw, mh) : 0;
    double det = analysed * HAL_CAM_FPS * pic_us(b, HAL_SUB_W, HAL_SUB_H);
    double dec = (b->rate_shown_only ? (grid > main ? grid : main) : grid + main) + det;
    r->busy_pct = (unsigned)(dec / 10000 + 0.5);
    /* the grid state: its pictures decoded, and each tile scaled at the
     * tick (or at its camera's rate where only new pictures are) */
    unsigned hz = b->tile_hz ? b->tile_hz : HAL_CAM_FPS;
    r->jobs_s = (unsigned)(channels + analysed) * HAL_CAM_FPS + (unsigned)channels * hz;
    r->scl_mpx = (unsigned)((double)channels * HAL_SUB_W * HAL_SUB_H * hz / 1e6 + 0.5);
    r->slots = (unsigned)(channels + analysed);
}

/* The first limit `r` is past ("" none), as words into why; past
 * warn_pct of any, which into warn ("" none). */
static int rates_check(const hal_mem_budget_t *b, int channels, const rates_t *r, char *why, size_t wcap, char *warn,
                       size_t ncap)
{
    unsigned wp = b->warn_pct ? b->warn_pct : 80;
    why[0] = 0;
    if (warn) warn[0] = 0;
    if (b->dec_slots > 0 && r->slots > (unsigned)b->dec_slots) {
        snprintf(why, wcap, "%u decoders at once (a split of all %d and the channels analysed), the decoder driver "
                            "takes %d", r->slots, channels, b->dec_slots);
        return -1;
    }
    if (b->dec_busy_pct && (b->dec_pic_us || b->dec_mpx_us) && r->busy_pct > b->dec_busy_pct) {
        snprintf(why, wcap, "the decoder engine would be %u %% busy at %d fps, it keeps up to %u %%", r->busy_pct,
                 HAL_CAM_FPS, b->dec_busy_pct);
        return -1;
    }
    if (b->pipe_jobs_s && r->jobs_s > b->pipe_jobs_s) {
        snprintf(why, wcap, "%u pictures and scaler jobs a second (each tile scaled %u times), about %u at most",
                 r->jobs_s, b->tile_hz ? b->tile_hz : HAL_CAM_FPS, b->pipe_jobs_s);
        return -1;
    }
    if (b->scl_mpx_s && r->scl_mpx > b->scl_mpx_s) {
        snprintf(why, wcap, "the scaler would take %u Mpx/s, it keeps up with about %u", r->scl_mpx, b->scl_mpx_s);
        return -1;
    }
    if (!warn) return 0;
    size_t k = 0;
#define WARN_PUT(...) (k += (size_t)snprintf(warn + k, k < ncap ? ncap - k : 0, __VA_ARGS__))
#define WARN_ADD(...) (k ? WARN_PUT("; ") : 0, WARN_PUT(__VA_ARGS__))
    if (b->dec_busy_pct && (b->dec_pic_us || b->dec_mpx_us) && r->busy_pct * 100 > b->dec_busy_pct * wp)
        WARN_ADD("the decoder engine %u %% busy (of %u)", r->busy_pct, b->dec_busy_pct);
    if (b->pipe_jobs_s && r->jobs_s * 100 > b->pipe_jobs_s * wp)
        WARN_ADD("%u pictures and scaler jobs a second (of about %u)", r->jobs_s, b->pipe_jobs_s);
    if (b->scl_mpx_s && r->scl_mpx * 100 > b->scl_mpx_s * wp)
        WARN_ADD("the scaler at %u Mpx/s (of about %u)", r->scl_mpx, b->scl_mpx_s);
    if (b->dec_slots > 0 && r->slots * 100 > (unsigned)b->dec_slots * wp)
        WARN_ADD("%u of the driver's %d decoders", r->slots, b->dec_slots);
#undef WARN_ADD
#undef WARN_PUT
    if (k >= ncap && ncap) warn[ncap - 1] = 0;
    return 0;
}

static void rates_set(nvr_row_t *o, const rates_t *r)
{
    o->busy_pct = r->busy_pct;
    o->jobs_s = r->jobs_s;
    o->scl_mpx = r->scl_mpx;
    o->slots = r->slots;
}

static void lack(nvr_kind_t *k, unsigned need, unsigned left)
{
    k->fits = 0;
    k->need_kb = need;
    snprintf(k->why, sizeof k->why, "needs %u MB of video memory, %u MB left", mb(need), left / 1024);
}

void nvr_row(const hal_mem_budget_t *b, const nvr_models_t *m, int channels, nvr_res_t res, int disp, nvr_row_t *o)
{
    nvr_row_play(b, m, channels, res, disp, 0, o);
}

int nvr_play_counts(int cap, int *out, int max)
{
    /* the live view's grids: the squares and 10 (2+8), up to cap */
    static const int k[] = { 1, 4, 9, 10, 16, 25, 36, 49, 64 };
    int n = 0;
    for (size_t i = 0; i < sizeof k / sizeof k[0] && n < max; ++i)
        if (k[i] <= cap) out[n++] = k[i];
    return n;
}

int nvr_play_offered(const hal_mem_budget_t *b, const nvr_models_t *m, const int *rows, int n_rows, nvr_res_t res,
                     int disp, int *out, int max)
{
    int cap = 0;
    for (int i = 0; i < n_rows; ++i)
        if (rows[i] > cap) cap = rows[i];
    int c[16], nc = nvr_play_counts(cap, c, 16), n = 0;
    for (int i = 0; i < nc && n < max; ++i) {
        int fits = c[i] == 1;
        for (int r = 0; r < n_rows && !fits; ++r) {
            if (rows[r] < c[i]) continue;
            nvr_row_t o;
            nvr_row_play(b, m, rows[r], res, disp, c[i], &o);
            fits = o.fits;
        }
        if (fits) out[n++] = c[i];
    }
    return n;
}

/* How many cameras play at once from their sub-streams in the room the
 * row lays out for its decoders (with no analytics, the free memory too:
 * nothing else takes it): the live grid's, given back while Playback is
 * open, or the main streams', the larger; the playback's main streams
 * (play_n, which may play among them: Main chosen, or a camera with no
 * sub-stream) keep theirs, the rest takes sub-streams. Then the
 * decoder's sessions and the engine's measured rates, as a grid of that
 * many. At most the row's channels. */
static int play_subs_of(const hal_mem_budget_t *b, const nvr_row_t *o, int channels, int disp)
{
    if (!o->fits || disp != HAL_DISP_LIVE || b->max_decoders < 0 || channels < 1) return 0;
    unsigned one = nvr_dec_cost_kb(&b->dec, HAL_SUB_W, HAL_SUB_H);
    one += one / 8 * b->dec_spare_8ths;
    unsigned once = nvr_dec_once_kb(&b->dec, HAL_SUB_W, HAL_SUB_H);
    unsigned mains = o->play_kb > o->main_kb ? o->play_kb : o->main_kb;
    unsigned grid = o->grid_kb + o->side_kb;
    uint64_t room = o->shown_only ? (grid > mains ? grid : mains) : (uint64_t)o->grid_kb + mains;
    if (!b->analytics) room += o->left_kb;
    int n = channels;
    if (one) {
        /* the main streams' decoders (and the buffer kept once at their
         * size, which a sub-stream's fits) first, else the sub-stream's once */
        uint64_t keep = o->play_kb ? o->play_kb : once;
        uint64_t k = (room > keep ? (room - keep) / one : 0) + (unsigned)o->play_n;
        if (k < (uint64_t)n) n = (int)k;
    }
    if (b->max_decoders > 0 && n > b->max_decoders) n = b->max_decoders;
    char why[120];
    while (n > 0) {
        rates_t rt;
        rates_of(b, n, HAL_SUB_W, HAL_SUB_H, 0, &rt);
        if (rates_check(b, n, &rt, why, sizeof why, NULL, 0) == 0) break;
        --n;
    }
    return n;
}

void nvr_play_limits(const hal_mem_budget_t *b, int channels, nvr_res_t res, int disp, int play_n, int *main_n,
                     int *sub_n)
{
    if (play_n < 1) play_n = 1;
    if (play_n > channels && channels > 0) play_n = channels;
    *main_n = play_n;
    *sub_n = channels > 0 ? channels : 0;
    /* no live view: nothing plays on the screen, the web's browser
     * decodes its own (every channel) */
    if (!b || channels < 1 || disp != HAL_DISP_LIVE) return;
    nvr_row_t o;
    nvr_row_play(b, NULL, channels, res, disp, play_n, &o);
    /* a row that does not fit (a mode saved for another board): the
     * channels themselves, as the live view takes them */
    if (o.fits) *sub_n = o.play_subs;
    if (*sub_n < *main_n) *sub_n = *main_n;
}

void nvr_row_play(const hal_mem_budget_t *b, const nvr_models_t *m, int channels, nvr_res_t res, int disp, int play_n,
                  nvr_row_t *o)
{
    memset(o, 0, sizeof *o);
    o->channels = channels;
    if (!b) return;
    nvr_models_t d = { 0 };
    if (m) d = *m;
    unsigned det_arena = d.det_arena_kb ? d.det_arena_kb : b->det_arena_kb;
    unsigned plate_arena = d.plate_arena_kb ? d.plate_arena_kb : b->plate_arena_kb;
    unsigned face_arena = d.face_arena_kb ? d.face_arena_kb : b->face_arena_kb;
    unsigned embed_arena = d.embed_arena_kb ? d.embed_arena_kb : b->embed_arena_kb;
    unsigned det_us = d.det_us ? d.det_us : b->det_us;

    unsigned mw = res ? nvr_res_w(res) : b->max_w, mh = res ? nvr_res_h(res) : b->max_h;
    o->video_kb = b->video_kb;
    o->base_kb = b->base_kb;
    o->display_kb = (disp != HAL_DISP_NONE ? b->gui_kb + b->zero_kb : 0) + (disp == HAL_DISP_LIVE ? b->plane_kb : 0);
    if (disp == HAL_DISP_LIVE && b->max_decoders >= 0) {
        /* every tile at once (a split of them all) shows its sub-stream */
        unsigned one = main_cost_kb(b, mw, mh), once = nvr_dec_once_kb(&b->dec, mw, mh);
        int mains = b->main_decoders > 0 ? b->main_decoders : 0;
        o->grid_kb = (unsigned)channels * nvr_dec_cost_kb(&b->dec, HAL_SUB_W, HAL_SUB_H);
        o->main_kb = (unsigned)mains * one;
        o->side_kb = mains ? one : 0;
        /* the room the platform lays out beside them */
        o->grid_kb += o->grid_kb / 8 * b->dec_spare_8ths;
        o->main_kb += o->main_kb / 8 * b->dec_spare_8ths;
        o->side_kb += o->side_kb / 8 * b->dec_spare_8ths;
        o->main_kb += once;
        if (mains) o->side_kb += once;
        if (b->shown_only && b->side_subs > 0 && mains) {
            int beside = channels - 1 < b->side_subs ? channels - 1 : b->side_subs;
            unsigned most = o->grid_kb > o->main_kb ? o->grid_kb : o->main_kb;
            unsigned both = o->side_kb + (unsigned)(beside > 0 ? beside : 0) * (o->grid_kb / (unsigned)(channels > 0 ? channels : 1));
            o->wish_kb = both > most ? both - most : 0;
            o->side_kb = 0;
        }
        /* a playback of play_n main streams at once */
        if (play_n > 0) {
            o->play_n = play_n;
            o->play_kb = (unsigned)play_n * one;
            o->play_kb += o->play_kb / 8 * b->dec_spare_8ths;
            o->play_kb += once;
        }
    }
    o->shown_only = b->shown_only;
    if (o->shown_only && o->main_kb > o->grid_kb + o->side_kb) {
        o->mains_peak = 1;
        snprintf(o->note, sizeof o->note, "full screen and %d main streams take more than %d tiles",
                 b->main_decoders, channels);
    }
    uint64_t used = (uint64_t)nvr_dec_kb(o);
    o->fits = used <= b->video_kb;
    o->left_kb = o->fits ? (unsigned)(b->video_kb - used) : 0;
    if (o->fits && disp == HAL_DISP_LIVE && b->max_decoders > 0 && channels > b->max_decoders) {
        /* a split of them all decodes every tile at once */
        o->fits = 0;
        o->left_kb = 0;
        snprintf(o->why, sizeof o->why, "needs %d decoders, it has %d", channels, b->max_decoders);
        for (int k = 0; k < NVR_KINDS; ++k)
            snprintf(o->kind[k].why, sizeof o->kind[k].why, "the channels do not fit");
        return;
    }
    if (!o->fits) {
        snprintf(o->why, sizeof o->why, "needs %u MB of video memory, it has %u MB", mb((unsigned)used),
                 b->video_kb / 1024);
        for (int k = 0; k < NVR_KINDS; ++k)
            snprintf(o->kind[k].why, sizeof o->kind[k].why, "the channels do not fit");
        return;
    }
    if (o->play_kb > o->main_kb && (!o->shown_only || o->play_kb > o->grid_kb + o->side_kb)) {
        o->play_peak = 1;
        o->mains_peak = 0;
        /* "Only the tiles on screen are decoded" heads the note: said
         * where that is so, else the playback's room is beside the grid's */
        if (o->shown_only) snprintf(o->note, sizeof o->note, "a playback of %d main streams sets it", o->play_n);
    }
    if (o->fits && o->play_n && b->max_decoders > 0 && o->play_n > b->max_decoders) {
        o->fits = 0;
        o->left_kb = 0;
        snprintf(o->why, sizeof o->why, "playback of %d needs %d decoders, it has %d", o->play_n, o->play_n,
                 b->max_decoders);
        for (int k = 0; k < NVR_KINDS; ++k)
            snprintf(o->kind[k].why, sizeof o->kind[k].why, "the channels do not fit");
        return;
    }
    /* the playback's rates: its sessions must open; past the engine's rate
     * it plays keyframes (playback.h's play_set_rate), said */
    if (o->fits && o->play_n && (b->dec_pic_us || b->dec_mpx_us) && b->dec_busy_pct) {
        unsigned pw = mw, ph = mh;
        int beside = b->rate_shown_only ? 0 : channels;
        if (b->dec_slots > 0 && o->play_n + beside > b->dec_slots) {
            o->fits = 0;
            o->left_kb = 0;
            if (beside)
                snprintf(o->why, sizeof o->why, "playback of %d beside the grid needs %d decoders, the driver takes %d",
                         o->play_n, o->play_n + beside, b->dec_slots);
            else
                snprintf(o->why, sizeof o->why, "playback of %d needs %d decoders, the driver takes %d", o->play_n,
                         o->play_n, b->dec_slots);
            for (int k = 0; k < NVR_KINDS; ++k)
                snprintf(o->kind[k].why, sizeof o->kind[k].why, "the channels do not fit");
            return;
        }
        double each = pic_us(b, pw, ph), cap_us = b->dec_busy_pct * 10000.0;
        double grid_us = beside * HAL_CAM_FPS * pic_us(b, HAL_SUB_W, HAL_SUB_H);
        double need = o->play_n * HAL_CAM_FPS * each + grid_us;
        if (need > cap_us) {
            double left = cap_us > grid_us ? cap_us - grid_us : 0;
            unsigned fps = (unsigned)(left / (o->play_n * each));
            snprintf(o->play_note, sizeof o->play_note, "%d main streams play keyframes (every picture: about %u fps each)",
                     o->play_n, fps);
        }
    }
    /* the rates of the live view alone (nothing decoded otherwise) */
    const int grid_ch = disp == HAL_DISP_LIVE && b->max_decoders >= 0 ? channels : 0;
    rates_t rt;
    rates_of(b, grid_ch, mw, mh, 0, &rt);
    rates_set(o, &rt);
    if (rates_check(b, channels, &rt, o->why, sizeof o->why, o->rate_note, sizeof o->rate_note) < 0) {
        o->fits = 0;
        o->left_kb = 0;
        for (int k = 0; k < NVR_KINDS; ++k)
            snprintf(o->kind[k].why, sizeof o->kind[k].why, "the channels do not fit");
        return;
    }
    o->play_subs = play_subs_of(b, o, channels, disp);
    if (!b->analytics) {
        for (int k = 0; k < NVR_KINDS; ++k)
            snprintf(o->kind[k].why, sizeof o->kind[k].why, "this recorder has no engine for it");
        return;
    }
    unsigned chan = nvr_mem_at(b->det_chan, b->n_det_chan, HAL_SUB_W, HAL_SUB_H);
    unsigned det = det_arena + b->det_kb + chan;
    unsigned face = face_arena + b->face_kb;
    unsigned need[NVR_KINDS];
    need[NVR_K_DETECT] = det;
    need[NVR_K_PLATE] = det + plate_arena + b->plate_kb + nvr_mem_at(b->key, b->n_key, mw, mh);
    need[NVR_K_FACE] = det + face;
    need[NVR_K_LOITER] = det;
    need[NVR_K_EMBED] = det + face + embed_arena + b->embed_kb;
    for (int k = 0; k < NVR_KINDS; ++k) {
        if (need[k] <= o->left_kb) {
            o->kind[k].fits = 1;
            o->kind[k].need_kb = need[k];
        } else {
            lack(&o->kind[k], need[k], o->left_kb);
        }
    }
    /* What every kind that fits takes beside the channels; the rest is
     * theirs. */
    if (!o->kind[NVR_K_DETECT].fits) return;
    unsigned fixed = det - chan;
    if (o->kind[NVR_K_PLATE].fits) fixed += need[NVR_K_PLATE] - det;
    if (o->kind[NVR_K_EMBED].fits) fixed += need[NVR_K_EMBED] - det;
    else if (o->kind[NVR_K_FACE].fits) fixed += face;
    unsigned room = o->left_kb > fixed ? o->left_kb - fixed : 0;
    int n = chan ? (int)(room / chan) : channels;
    if (n > channels) n = channels;
    /* a kind's need was judged with one channel: there is room for it */
    if (n < 1) n = 1;
    /* and each channel analysed is a decoder of its sub-stream: the
     * sessions and the engine's time left beside the grid */
    char why[120];
    while (n > 0) {
        rates_of(b, grid_ch, mw, mh, n, &rt);
        if (rates_check(b, channels, &rt, why, sizeof why, NULL, 0) == 0) break;
        --n;
    }
    if (!n) {
        /* not one: no kind can run beside this live view */
        for (int k = 0; k < NVR_KINDS; ++k)
            if (o->kind[k].fits) {
                o->kind[k].fits = 0;
                if (b->dec_slots > 0 && (unsigned)grid_ch >= (unsigned)b->dec_slots)
                    snprintf(o->kind[k].why, sizeof o->kind[k].why,
                             "no decoder left beside the live view (the driver's sessions)");
                else
                    snprintf(o->kind[k].why, sizeof o->kind[k].why,
                             "no decoder left beside the live view (the engine's time)");
            }
        return;
    }
    rates_set(o, &rt);
    rates_check(b, channels, &rt, why, sizeof why, o->rate_note, sizeof o->rate_note);
    o->analysed = n;
    /* the engine's second shared by the channels: each looked at once in
     * n looks' time */
    if (det_us && b->npu_us) o->look_ms = (unsigned)(((uint64_t)det_us * (unsigned)n * 1000 + b->npu_us - 1) / b->npu_us);
}

static int kind_fits(const hal_mem_budget_t *b, const nvr_models_t *m, int ch, nvr_res_t r, int d, int kind)
{
    nvr_row_t o;
    nvr_row(b, m, ch, r, d, &o);
    return o.fits && o.kind[kind].fits;
}

int nvr_mode_need(const hal_mem_budget_t *b, const nvr_models_t *m, int channels, nvr_res_t res, int disp, int kind,
                  char *out, size_t cap)
{
    out[0] = 0;
    if (!b || kind < 0 || kind >= NVR_KINDS) return -1;
    if (kind_fits(b, m, channels, res, disp, kind)) return 0;
    static const char *const dn[] = { "", "menus only", "no local display" };
    nvr_res_t cls[NVR_RES_N];
    int nc = nvr_classes(b, cls, NVR_RES_N);
    /* the same channels and display, a smaller picture */
    for (int i = nc - 1; i >= 0; --i)
        if (cls[i] < res && kind_fits(b, m, channels, cls[i], disp, kind)) {
            snprintf(out, cap, "needs mode %d channels at %s%s%s (Operation > Mode)", channels, nvr_res_name(cls[i]),
                     disp ? ", " : "", dn[disp]);
            return 1;
        }
    /* a display that decodes less */
    for (int d = disp + 1; d <= HAL_DISP_NONE; ++d)
        if (kind_fits(b, m, channels, res, d, kind)) {
            snprintf(out, cap, "needs mode %d channels at %s, %s (Operation > Mode)", channels, nvr_res_name(res), dn[d]);
            return 1;
        }
    /* fewer channels */
    int counts[8], n = nvr_counts(channels, counts, 8);
    for (int i = n - 1; i >= 0; --i)
        if (counts[i] < channels && kind_fits(b, m, counts[i], res, disp, kind)) {
            snprintf(out, cap, "needs mode %d channels at %s%s%s (Operation > Mode)", counts[i], nvr_res_name(res),
                     disp ? ", " : "", dn[disp]);
            return 1;
        }
    snprintf(out, cap, "does not fit this recorder's video memory in any mode");
    return -1;
}

static _Atomic int g_boot_res, g_boot_disp, g_boot_ch;

void nvr_boot_set(nvr_res_t res, int disp, int channels)
{
    g_boot_res = res;
    g_boot_disp = disp;
    g_boot_ch = channels;
}

nvr_res_t nvr_boot_res(int *disp, int *channels)
{
    if (disp) *disp = g_boot_disp;
    if (channels) *channels = g_boot_ch;
    return (nvr_res_t)g_boot_res;
}

int nvr_boot_pending(const char *max_res, const char *display, int channels)
{
    int bd, bch;
    nvr_res_t br = nvr_boot_res(&bd, &bch);
    if (bch <= 0) return 0;
    /* as main.c's tell_mode reads them: the display only with a size */
    nvr_res_t r = nvr_res_parse(max_res);
    int d = r == NVR_RES_NONE ? HAL_DISP_LIVE : nvr_disp_parse(display);
    if (d < 0) d = HAL_DISP_LIVE;
    return r != br || d != bd || channels != bch;
}

static _Atomic int g_boot_play_n = -1;

void nvr_boot_play_set(int n) { g_boot_play_n = n; }

int nvr_boot_play_n(void) { return g_boot_play_n; }

int nvr_boot_play_pending(int n)
{
    /* nothing laid out for a playback yet (no picture size chosen): none */
    if (g_boot_play_n < 0 || g_boot_ch <= 0) return 0;
    return n != g_boot_play_n;
}

void nvr_boot_play_limits(const hal_mem_budget_t *b, int slots, int *main_n, int *sub_n)
{
    int disp, ch;
    nvr_res_t res = nvr_boot_res(&disp, &ch);
    /* none laid out (no size chosen, or a board that trades nothing): one
     * main stream, what the Mode counted before (the default) */
    int play_n = g_boot_play_n < 1 ? 1 : g_boot_play_n;
    if (ch < 1) ch = slots;
    nvr_play_limits(b, ch, res, disp, play_n, main_n, sub_n);
    if (slots > 0 && *sub_n > slots) *sub_n = slots;
    if (*main_n > *sub_n) *main_n = *sub_n;
    if (*main_n < 1) *main_n = 1;
    if (*sub_n < 1) *sub_n = 1;
}

void nvr_boot_whys(const hal_mem_budget_t *b, char why[][96], int n)
{
    for (int k = 0; k < n; ++k) why[k][0] = 0;
    int d, ch;
    nvr_res_t r = nvr_boot_res(&d, &ch);
    /* no analytics in the trade (a board without an engine): no kind fits
     * any mode, and the platform's own reasons stand */
    if (!b || !b->analytics || r == NVR_RES_NONE || ch <= 0) return;
    for (int k = 0; k < n && k < NVR_KINDS; ++k) nvr_mode_need(b, NULL, ch, r, d, k, why[k], sizeof why[k]);
}

int nvr_counts(int cap, int *out, int max)
{
    static const int k[] = { 4, 9, 10, 16, 32, 36, 64 };
    int n = 0, last = 0;
    for (size_t i = 0; i < sizeof k / sizeof k[0] && n < max; ++i)
        if (k[i] <= cap) out[n++] = last = k[i];
    if (cap > 0 && cap != last && n < max) out[n++] = cap;
    return n;
}

int nvr_classes(const hal_mem_budget_t *b, nvr_res_t *out, int max)
{
    int n = 0;
    for (int r = 1; b && r < NVR_RES_N && n < max; ++r) {
        /* a class whose either side the decoder does not take is not offered;
         * 4MP's 2688 wide counts as 2560 wide (its other shape), 5MP's
         * 2592x1944 as 2560x1920 */
        unsigned w = r == NVR_RES_4MP ? 2560 : r == NVR_RES_5MP ? 2560 : k_res[r].w;
        unsigned h = r == NVR_RES_4MP ? 1440 : r == NVR_RES_5MP ? 1920 : k_res[r].h;
        if (b->max_w && b->max_h && (w > b->max_w || h > b->max_h)) continue;
        out[n++] = (nvr_res_t)r;
    }
    return n;
}

unsigned nvr_dec_kb(const nvr_row_t *r)
{
    /* only the tiles on screen decoded: the grid with a main stream
     * decoded beside it (a still, a thumbnail), or the main streams alone
     * (full screen and a playback, the grid closed), the larger */
    unsigned grid = r->grid_kb + r->side_kb;
    /* a playback: in the main streams' place (the grid's tiles hidden
     * meanwhile where only shown tiles decode), the larger of the two */
    unsigned mains = r->play_kb > r->main_kb ? r->play_kb : r->main_kb;
    unsigned dec = r->shown_only ? (grid > mains ? grid : mains) : r->grid_kb + mains;
    return r->base_kb + r->display_kb + dec;
}

nvr_res_t nvr_res_default(const hal_mem_budget_t *b)
{
    nvr_res_t cls[NVR_RES_N];
    int n = nvr_classes(b, cls, NVR_RES_N);
    if (!n) return NVR_RES_NONE;
    if (!b->def_w || !b->def_h) return cls[n - 1];
    uint64_t most = (uint64_t)b->def_w * b->def_h;
    while (n > 1 && (uint64_t)nvr_res_w(cls[n - 1]) * nvr_res_h(cls[n - 1]) > most) --n;
    return cls[n - 1];
}

unsigned nvr_zero_kb(const hal_mem_budget_t *b, unsigned w, unsigned h)
{
    return b ? (unsigned)(((uint64_t)w * h * b->zero_bpp + 1023) >> 10) : 0;
}

/* A decoder of the stream's own size and reference frames. */
static uint64_t stream_kb(const hal_mem_budget_t *b, const nvr_stream_t *s)
{
    hal_dec_cost_t d = b->dec;
    d.pics = (d.pics > b->dec_refs ? d.pics - b->dec_refs : 0) + s->refs;
    return nvr_dec_cost_kb(&d, s->w, s->h);
}

unsigned nvr_cams_extra_kb(const hal_mem_budget_t *b, const nvr_cam_t *cams, int n, int channels, nvr_res_t res,
                           int disp, int play_n)
{
    if (!b || !b->dec_refs || disp != HAL_DISP_LIVE || b->max_decoders < 0 || channels < 1) return 0;
    nvr_row_t o;
    nvr_row_play(b, NULL, channels, res, disp, play_n, &o);
    unsigned mw = res ? nvr_res_w(res) : b->max_w, mh = res ? nvr_res_h(res) : b->max_h;
    if (n > channels) n = channels;
    /* a channel with no camera, or none seen yet, as the table costs it */
    uint64_t sub = nvr_dec_cost_kb(&b->dec, HAL_SUB_W, HAL_SUB_H), grid = (uint64_t)(channels - n) * sub, main = 0, mains = 0;
    for (int i = 0; i < n; ++i) {
        const nvr_stream_t *m = &cams[i].main, *s = &cams[i].sub;
        /* over the mode's size it is shown from its sub-stream */
        uint64_t mk = m->w && (uint64_t)m->w * m->h <= (uint64_t)mw * mh ? stream_kb(b, m) : 0;
        grid += s->w ? stream_kb(b, s) : cams[i].no_sub && mk ? mk : sub;
        if (mk > main) main = mk;
    }
    /* the playback's cameras: any of them, the largest at worst */
    mains = (uint64_t)(play_n > 0 ? play_n : 1) * main;
    uint64_t need = grid + (o.side_kb ? main : 0), plan = (uint64_t)o.grid_kb + o.side_kb;
    if (o.shown_only) {
        uint64_t p = o.main_kb > o.play_kb ? o.main_kb : o.play_kb;
        if (mains > need) need = mains;
        if (p > plan) plan = p;
    } else {
        need = grid + mains;
        plan = (uint64_t)o.grid_kb + (o.play_kb > o.main_kb ? o.play_kb : o.main_kb);
    }
    return need > plan ? (unsigned)(need - plan) : 0;
}

int nvr_split(const hal_mem_budget_t *b, unsigned total_mb, unsigned os_min, int channels, nvr_res_t res, int disp,
              int play_n, unsigned extra_kb, unsigned *mmz_mb, unsigned *os_mb, unsigned *want_mb)
{
    *mmz_mb = *os_mb = 0;
    if (want_mb) *want_mb = 0;
    if (!b || !total_mb) return -1;
    nvr_res_t cls[NVR_RES_N], def = nvr_res_default(b);
    int n = 1;
    if (res != NVR_RES_NONE) cls[0] = res;
    else for (n = nvr_classes(b, cls, NVR_RES_N); n > 1 && cls[n - 1] != def;) --n;
    for (int i = n - 1; i >= 0; --i) {
        nvr_row_t r;
        nvr_row_play(b, NULL, channels, cls[i], disp, play_n < channels ? play_n : channels, &r);
        unsigned kb = nvr_dec_kb(&r), mmz = (kb + 1023) / 1024;
        if (mmz + os_min > total_mb) continue;
        unsigned want = (unsigned)(((uint64_t)kb + extra_kb + 1023) / 1024);
        if (want_mb) *want_mb = want;
        /* what is asked for beside the mode, as far as Linux can spare it */
        want = (unsigned)(((uint64_t)kb + extra_kb + r.wish_kb + 1023) / 1024);
        if (want + os_min > total_mb) want = total_mb - os_min;
        *mmz_mb = want;
        *os_mb = total_mb - want;
        return 0;
    }
    return -1;
}

unsigned nvr_nvtm_arena_kb(const char *path)
{
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    unsigned char h[12];
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    if (got != sizeof h || memcmp(h, "NVTM", 4)) return 0;
    uint32_t ver = h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
    uint32_t arena = h[8] | (uint32_t)h[9] << 8 | (uint32_t)h[10] << 16 | (uint32_t)h[11] << 24;
    return ver == 1 ? (arena + 1023) / 1024 : 0;
}

/* ---- this recorder's networks (not pure: the models directories) ------------------------- */

static unsigned arena_of(const char *name)
{
    char p[MODELS_PATH + MODELS_FILE];
    return models_path(name, p, sizeof p) == 0 ? nvr_nvtm_arena_kb(p) : 0;
}

void nvr_models_find(nvr_models_t *m)
{
    memset(m, 0, sizeof *m);
    m->det_arena_kb = arena_of("yolov8n.nvtm");
    m->face_arena_kb = arena_of(MODELS_FACE);
    m->embed_arena_kb = arena_of("sface-112.nvtm");
    /* the plate set in use (else the first whole one): its networks together */
    char want[48];
    models_plates(want, sizeof want);
    models_set_t *s = calloc(16, sizeof *s);
    int n = s ? models_sets_all(s, 16) : 0, k = -1;
    for (int i = 0; i < n && k < 0; ++i)
        if (s[i].complete && (!want[0] || !strcmp(s[i].name, want))) k = i;
    for (int f = 0; k >= 0 && f < s[k].n_files; ++f) {
        const char *name = s[k].file[f].name;
        size_t len = strlen(name);
        if (len < 5 || strcmp(name + len - 5, ".nvtm")) continue;
        char p[MODELS_PATH + MODELS_FILE + 2];
        snprintf(p, sizeof p, "%s/%s", s[k].dir, name);
        m->plate_arena_kb += nvr_nvtm_arena_kb(p);
    }
    free(s);
}
