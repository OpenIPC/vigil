/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_camset_all.c — IPC Settings > All channels: every camera's Encode or
 * Light in a table, a camera a row, over the window that opened it. A value
 * chosen in the first row goes to every camera that offers it; any cell can
 * be changed by itself. Save writes the cameras that changed, side by side,
 * and each row says how it went.
 *
 * A row keeps only what was chosen: what the camera has and offers is the
 * core's (ui_camset_t, get), and the choices are put over it each time the
 * row is worked out, with what an encoding choice leaves of the others
 * (fit). A cell is a label; the drop-down is made on it when it is clicked. */
#define _DEFAULT_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_camset_int.h"
#include "ui_i18n.h"
#include "ui_theme.h"

#define POLL_MS 200
#define COLS    8
#define CHOICES 64
#define SIZES   64
#define NONE    INT32_MIN

enum { C_CODEC, C_RES, C_FPS, C_RC, C_QUALITY, C_BITRATE, C_GOP, C_AUDIO };
static const char *const ENC_HEAD[COLS] = { N_("Codec"), N_("Resolution"), N_("Frame rate"), N_("Bitrate mode"),
                                            N_("Quality"), N_("Bitrate, kbit/s"), N_("GOP, s"), N_("Sound") };
/* The light's: the day/night mode, then settings by their id. */
#define L_MODE (-1)
static const int LIGHT[COLS] = { L_MODE, UI_CSX_DN_SWITCH, UI_CSX_DN_SENS, UI_CSX_WHITE, UI_CSX_WHITE_LEVEL,
                                 UI_CSX_WHITE_SECS, UI_CSX_WHITE_SENS, UI_CSX_BACKLIGHT };

typedef struct {
    int n, v[CHOICES];
    char t[CHOICES][28];
} list_t;

enum { R_IDLE, R_READ, R_WRITE };
typedef struct {
    int       ch, waiting;              /* R_* */
    unsigned  gen;
    int       pick[2][COLS];            /* chosen here, NONE: not; by stream (the light's in the first) */
    int       bad;                      /* the last write's outcome: 0 none, -1 taken, 1 not or in part */
    char      why[200];
    lv_obj_t *cell[COLS], *mark;
} row_t;

typedef struct {
    int         light, st;              /* the page; the stream shown */
    int         n, saving, wrote;
    row_t      *r;
    ui_cs_t     cur;                    /* work_out's: a camera as it is, */
    ui_cs_set_t want;                   /* and with the row's choices */
    ui_cs_res_t size[SIZES];            /* every camera's resolutions: a choice is its index */
    int         n_size;
    lv_obj_t   *panel, *state, *note, *body, *all[COLS], *tab[2], *save, *cancel;
    lv_obj_t   *dd;                     /* the drop-down over a cell */
    int         dd_row, dd_col, dd_v[CHOICES + 1];
    int         all_v[COLS][CHOICES + 1];
    lv_timer_t *timer;
    void      (*closed)(int wrote);
} all_t;
static all_t *A;

static const ui_camset_t *CS(void) { return ui_model()->camset; }
static int has(ui_range_t r) { return r.min <= r.max; }

/* ---- a cell: what it offers, says and sets ---------------------------------------------- */

static int size_id(const ui_cs_res_t *r)
{
    for (int i = 0; i < A->n_size; ++i)
        if (r->w > 0 ? A->size[i].w == r->w && A->size[i].h == r->h : !A->size[i].w && !strcmp(A->size[i].name, r->name))
            return i;
    if (A->n_size == SIZES) return -1;
    A->size[A->n_size] = *r;
    return A->n_size++;
}

static int size_find(const ui_cs_stream_caps_t *c, int id)
{
    const ui_cs_res_t *r = &A->size[id];
    for (int i = 0; i < c->n_res; ++i)
        if (r->w > 0 ? c->res[i].w == r->w && c->res[i].h == r->h : !strcmp(c->res[i].name, r->name)) return i;
    return -1;
}

static int offered(const ui_cs_caps_t *c, int col)
{
    if (A->light) return LIGHT[col] == L_MODE ? c->image.daynight != 0 : has(c->x.r[LIGHT[col]]);
    const ui_cs_stream_caps_t *s = &c->stream[A->st];
    if (!s->present) return 0;
    switch (col) {
    case C_CODEC: return s->codecs != 0;
    case C_RES: return s->n_res > 0;
    case C_FPS: return has(s->fps);
    case C_RC: return s->rcs != 0;
    case C_QUALITY: return has(s->quality);
    case C_BITRATE: return has(s->bitrate);
    case C_GOP: return has(s->gop);
    default: return s->audio;
    }
}

/* Without effect as the others stand (as on the camera's own page). */
static int dead(const ui_cs_caps_t *c, const ui_cs_set_t *s, int col)
{
    if (A->light) {
        if (LIGHT[col] != UI_CSX_DN_SENS) return 0;
        return (has(c->x.r[UI_CSX_DN_SWITCH]) && s->x.v[UI_CSX_DN_SWITCH] > 0) ||
               (has(c->x.r[UI_CSX_DN_LEVEL]) && s->image.daynight < UI_DN_SMART);
    }
    const ui_cs_stream_t *v = &s->stream[A->st];
    if (!v->on) return 1;
    if (col == C_BITRATE) return CS()->rate_by_quality(c, s, A->st);
    return col == C_QUALITY && c->vbr_fps > 0 && v->rc == UI_RC_CBR;
}

/* A camera's GOP in frames, told in seconds: "1.6". */
static void gop_text(const ui_cs_stream_caps_t *c, const ui_cs_stream_t *v, char *t, size_t cap)
{
    if (c->gop_secs) {
        snprintf(t, cap, "%d", v->gop);
        return;
    }
    int d = v->fps > 0 ? (v->gop * 10 + v->fps / 2) / v->fps : 0;
    if (d % 10) snprintf(t, cap, "%d.%d", d / 10, d % 10);
    else snprintf(t, cap, "%d", d / 10);
}

static const char *word(int col, int v)
{
    if (A->light)
        return LIGHT[col] == L_MODE ? ui_camset_dn_word(v) : ui_camset_x_word(LIGHT[col], v);
    switch (col) {
    case C_CODEC: return ui_camset_codec_word(v);
    case C_RC: return v == UI_RC_CBR ? "CBR" : v == UI_RC_VBR ? "VBR" : "-";
    case C_AUDIO: return v ? _("On") : _("Off");
    default: return "-";
    }
}

static int six(ui_range_t r) { return r.min == 1 && r.max == 6; }

static void text_of(const ui_cs_caps_t *c, const ui_cs_set_t *s, int col, char *t, size_t cap)
{
    snprintf(t, cap, "-");
    if (!offered(c, col)) return;
    if (A->light) {
        int id = LIGHT[col], v = id == L_MODE ? s->image.daynight : s->x.v[id];
        if (id == L_MODE || c->x.opts[id]) snprintf(t, cap, "%s", word(col, v));
        else snprintf(t, cap, "%d", v);
        return;
    }
    const ui_cs_stream_t *v = &s->stream[A->st];
    const ui_cs_stream_caps_t *sc = &c->stream[A->st];
    switch (col) {
    case C_CODEC: snprintf(t, cap, "%s", word(col, v->codec)); break;
    case C_RES:
        if (v->res.w > 0) snprintf(t, cap, "%dx%d", v->res.w, v->res.h);
        else snprintf(t, cap, "%s", v->res.name);
        break;
    case C_FPS: snprintf(t, cap, "%d", v->fps); break;
    case C_RC: snprintf(t, cap, "%s", word(col, v->rc)); break;
    case C_QUALITY:
        if (six(sc->quality)) snprintf(t, cap, "%s", ui_camset_quality_word(v->quality));
        else snprintf(t, cap, "%d", v->quality);
        break;
    case C_BITRATE: snprintf(t, cap, "%d", v->bitrate); break;
    case C_GOP: gop_text(sc, v, t, cap); break;
    default: snprintf(t, cap, "%s", word(col, v->audio)); break;
    }
}

static void add(list_t *l, int v, const char *t)
{
    int at = 0;
    while (at < l->n && l->v[at] < v) ++at;
    if (l->n == CHOICES || (at < l->n && l->v[at] == v)) return;
    memmove(&l->v[at + 1], &l->v[at], (size_t)(l->n - at) * sizeof l->v[0]);
    memmove(&l->t[at + 1], &l->t[at], (size_t)(l->n - at) * sizeof l->t[0]);
    l->v[at] = v;
    snprintf(l->t[at], sizeof l->t[at], "%s", t);
    ++l->n;
}

static void add_num(list_t *l, int v)
{
    char t[16];
    snprintf(t, sizeof t, "%d", v);
    add(l, v, t);
}

/* A number's choices: every one of a short range, else usual ones. */
static void add_nums(list_t *l, ui_range_t r, const int *usual, int n)
{
    if (r.max - r.min <= 30 && !usual) {
        for (int v = r.min; v <= r.max; ++v) add_num(l, v);
        return;
    }
    if (usual) {
        for (int i = 0; i < n; ++i)
            if (usual[i] >= r.min && usual[i] <= r.max) add_num(l, usual[i]);
        return;
    }
    int step = (r.max - r.min + 9) / 10;
    for (int v = r.min; v < r.max; v += step) add_num(l, v);
    add_num(l, r.max);
}

/* What cell `col` can be set to on the camera (`c`, `s`), added to `l`. */
static void choices(const ui_cs_caps_t *c, const ui_cs_set_t *s, int col, list_t *l)
{
    static const int fps[] = { 1, 2, 3, 5, 6, 8, 10, 12, 15, 18, 20, 25, 30, 40, 50, 60, 90, 100, 120 };
    static const int rate[] = { 128, 256, 384, 512, 768, 1024, 1536, 2048, 2560, 3072, 4096, 5120, 6144, 8192, 10240,
                                12288, 16384 };
    static const int secs[] = { 5, 10, 15, 20, 30, 45, 60, 90, 120, 180, 300, 600 };
    if (!offered(c, col)) return;
    if (A->light) {
        int id = LIGHT[col];
        unsigned m = id == L_MODE ? c->image.daynight : c->x.opts[id];
        for (int i = 0; i < 32 && m; ++i, m >>= 1)
            if (m & 1) add(l, i, word(col, i));
        if (id != L_MODE && !c->x.opts[id])
            add_nums(l, c->x.r[id], id == UI_CSX_WHITE_SECS ? secs : NULL, sizeof secs / sizeof secs[0]);
        return;
    }
    const ui_cs_stream_caps_t *sc = &c->stream[A->st];
    char t[28];
    switch (col) {
    case C_CODEC:
        for (int i = 0; i < UI_CODEC_N; ++i)
            if (sc->codecs & 1u << i) add(l, i, word(col, i));
        break;
    case C_RES: {
        unsigned ok = CS()->res_ok(c, s, A->st);
        for (int i = 0; i < sc->n_res && i < UI_CS_RES_MAX; ++i) {
            int id = ok & 1u << i ? size_id(&sc->res[i]) : -1;
            const ui_cs_res_t *r = &sc->res[i];
            if (id < 0) continue;
            if (r->w > 0 && r->name[0]) snprintf(t, sizeof t, "%dx%d (%s)", r->w, r->h, r->name);
            else if (r->w > 0) snprintf(t, sizeof t, "%dx%d", r->w, r->h);
            else snprintf(t, sizeof t, "%s", r->name);
            add(l, id, t);
        }
        break;
    }
    case C_FPS: {
        ui_range_t r = { sc->fps.min, CS()->fps_max(c, s, A->st) };
        add_nums(l, r, r.max - r.min > 30 ? fps : NULL, sizeof fps / sizeof fps[0]);
        break;
    }
    case C_RC:
        for (int i = 0; i < UI_RC_N; ++i)
            if (sc->rcs & 1u << i) add(l, i, word(col, i));
        break;
    case C_QUALITY:
        if (six(sc->quality))
            for (int i = 1; i <= 6; ++i) add(l, i, ui_camset_quality_word(i));
        else add_nums(l, sc->quality, NULL, 0);
        break;
    case C_BITRATE: add_nums(l, sc->bitrate, rate, sizeof rate / sizeof rate[0]); break;
    case C_GOP: {
        ui_range_t r = sc->gop;
        int f = s->stream[A->st].fps > 0 ? s->stream[A->st].fps : UI_FPS_USUAL;
        if (!sc->gop_secs) r = (ui_range_t){ 1, sc->gop.max / f };
        if (r.min < 1) r.min = 1;
        if (r.max > 12) r.max = 12;
        add_nums(l, r, NULL, 0);
        break;
    }
    default: add(l, 0, word(col, 0)), add(l, 1, word(col, 1)); break;
    }
}

static int clamp(int v, ui_range_t r) { return v < r.min ? r.min : v > r.max ? r.max : v; }

/* `v` chosen for cell `col` of stream `st`: into `s`, where the camera
 * offers it; a number as near as it can. */
static void put(const ui_cs_caps_t *c, ui_cs_set_t *s, int st, int col, int v)
{
    if (A->light) {
        int id = LIGHT[col];
        if (id == L_MODE) {
            if (c->image.daynight & 1u << v) s->image.daynight = v;
        } else if (has(c->x.r[id])) {
            if (!c->x.opts[id]) s->x.v[id] = clamp(v, c->x.r[id]);
            else if (c->x.opts[id] & 1u << v) s->x.v[id] = v;
        }
        return;
    }
    const ui_cs_stream_caps_t *sc = &c->stream[st];
    ui_cs_stream_t *o = &s->stream[st];
    if (!sc->present || !o->on) return;
    switch (col) {
    case C_CODEC: if (sc->codecs & 1u << v) o->codec = v; break;
    case C_RES: {
        int i = size_find(sc, v);
        if (i >= 0 && (CS()->res_ok(c, s, st) & 1u << i)) o->res = sc->res[i];
        break;
    }
    case C_FPS: if (has(sc->fps)) o->fps = clamp(v, sc->fps); break;
    case C_RC: if (sc->rcs & 1u << v) o->rc = v; break;
    /* the six words are not another camera's numbers */
    case C_QUALITY: if (has(sc->quality) && (v <= 6 || !six(sc->quality))) o->quality = clamp(v, sc->quality); break;
    case C_BITRATE: if (has(sc->bitrate)) o->bitrate = clamp(v, sc->bitrate); break;
    case C_GOP: if (has(sc->gop)) o->gop = clamp(sc->gop_secs ? v : v * (o->fps > 0 ? o->fps : UI_FPS_USUAL), sc->gop); break;
    default: if (sc->audio) o->audio = v; break;
    }
}

/* ---- a row ------------------------------------------------------------------------------- */

/* The camera into A->cur, with what was chosen into A->want. 0: not read
 * yet, or it cannot be; one that was and is asked again has what it said. */
static int work_out(const row_t *r)
{
    CS()->get(r->ch, &A->cur);
    A->want = A->cur.set;
    if (A->cur.state != UI_CS_READY && !A->cur.caps.stream[0].present && !A->cur.caps.image.daynight) return 0;
    for (int st = 0; st < (A->light ? 1 : 2); ++st)
        for (int k = 0; k < COLS; ++k) {
            if (r->pick[st][k] == NONE) continue;
            put(&A->cur.caps, &A->want, st, k, r->pick[st][k]);
            if (!A->light) CS()->fit(&A->cur.caps, &A->cur.set, &A->want, st);
        }
    return 1;
}

/* The parts the choices change (after work_out): either stream's. */
static unsigned parts_changed(void)
{
    unsigned m = 0;
    int st0 = A->st;
    for (int st = 0; st < (A->light ? 1 : 2); ++st) {
        A->st = st;
        for (int k = 0; k < COLS; ++k) {
            char a[48], b[48];
            text_of(&A->cur.caps, &A->cur.set, k, a, sizeof a);
            text_of(&A->cur.caps, &A->want, k, b, sizeof b);
            if (strcmp(a, b)) m |= !A->light ? UI_CS_PART_ENC : LIGHT[k] == L_MODE ? UI_CS_PART_IMAGE : UI_CS_PART_LIGHT;
        }
    }
    A->st = st0;
    return m;
}

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static void show_row(row_t *r)
{
    int ok = work_out(r);
    for (int k = 0; k < COLS; ++k) {
        char a[48], b[48];
        lv_obj_t *l = lv_obj_get_child(r->cell[k], 0);
        int off = !ok || !offered(&A->cur.caps, k), still = off || r->waiting == R_WRITE || dead(&A->cur.caps, &A->want, k);
        snprintf(b, sizeof b, "-");
        a[0] = 0;
        if (!off) {
            text_of(&A->cur.caps, &A->cur.set, k, a, sizeof a);
            text_of(&A->cur.caps, &A->want, k, b, sizeof b);
        }
        set_text(l, ok || !r->waiting ? b : k ? "" : _("Reading..."));
        lv_obj_set_style_text_color(l, !off && strcmp(a, b) ? UI_C(ACCENT) : still ? UI_C(TEXT2) : UI_C(TEXT), 0);
        if (still) lv_obj_add_state(r->cell[k], LV_STATE_DISABLED);
        else lv_obj_remove_state(r->cell[k], LV_STATE_DISABLED);
    }
    set_text(r->mark, r->waiting == R_WRITE ? LV_SYMBOL_REFRESH : r->bad < 0 ? LV_SYMBOL_OK : r->bad ? LV_SYMBOL_WARNING : "");
    lv_obj_set_style_text_color(r->mark, r->bad < 0 ? UI_C(OK) : r->bad ? UI_C(WARN) : UI_C(TEXT2), 0);
}

/* The first row's choices: every camera's together. */
static void show_all(void)
{
    list_t *l = calloc(COLS, sizeof *l);
    if (!l) return;
    for (int i = 0; i < A->n; ++i)
        if (work_out(&A->r[i]))
            for (int k = 0; k < COLS; ++k)
                if (!dead(&A->cur.caps, &A->want, k)) choices(&A->cur.caps, &A->want, k, &l[k]);
    for (int k = 0; k < COLS; ++k) {
        char t[CHOICES * 28 + 4] = "-";
        size_t o = 1;
        for (int i = 0; i < l[k].n; ++i) {
            o += (size_t)snprintf(t + o, sizeof t - o, "\n%s", l[k].t[i]);
            A->all_v[k][i + 1] = l[k].v[i];
        }
        if (strcmp(lv_dropdown_get_options(A->all[k]), t)) lv_dropdown_set_options(A->all[k], t);
        lv_dropdown_set_selected(A->all[k], 0);
        if (l[k].n && !A->saving) lv_obj_remove_state(A->all[k], LV_STATE_DISABLED);
        else lv_obj_add_state(A->all[k], LV_STATE_DISABLED);
    }
    free(l);
}

static void show_state(void)
{
    int reading = 0, writing = 0, picked = 0;
    for (int i = 0; i < A->n; ++i) {
        const row_t *r = &A->r[i];
        reading += r->waiting == R_READ;
        writing += r->waiting == R_WRITE;
        for (int k = 0; k < 2 * COLS; ++k) picked |= r->pick[k / COLS][k % COLS] != NONE;
    }
    set_text(A->state, writing ? _("Writing to the cameras...") : reading ? _("Reading the cameras...") : "");
    if (writing || !picked) lv_obj_add_state(A->save, LV_STATE_DISABLED);
    else lv_obj_remove_state(A->save, LV_STATE_DISABLED);
    /* what went wrong, or is still to come, a line per camera */
    char t[1024] = "";
    size_t o = 0;
    for (int i = 0; i < A->n && o < sizeof t - 1; ++i)
        if (A->r[i].bad && A->r[i].why[0]) {
            char cam[48];
            ui_chan_ref(A->r[i].ch, cam, sizeof cam);
            int w = snprintf(t + o, sizeof t - o, "%s%s: %s", o ? "\n" : "", cam, A->r[i].why);
            if (w < 0) break;
            o += (size_t)w;
        }
    set_text(A->note, t);
    if (t[0]) lv_obj_remove_flag(A->note, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(A->note, LV_OBJ_FLAG_HIDDEN);
}

static void show(void)
{
    for (int i = 0; i < A->n; ++i) show_row(&A->r[i]);
    show_all();
    show_state();
}

/* ---- choosing ------------------------------------------------------------------------------ */

static void dd_drop(void)
{
    if (!A || !A->dd) return;
    lv_obj_t *d = A->dd;
    A->dd = NULL;
    lv_obj_delete_async(d);
    ui_popup_focus_obj(A->body);
}

static void dd_cb(lv_event_t *e)
{
    if (!A || lv_event_get_target(e) != A->dd) return;
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        row_t *r = &A->r[A->dd_row];
        r->pick[A->st][A->dd_col] = A->dd_v[lv_dropdown_get_selected(A->dd)];
        r->bad = 0;
        dd_drop();
        show_row(r);
        show_all();
        show_state();
    } else {
        dd_drop();
    }
}

/* A cell clicked: a drop-down of what it can be, open over it. */
static void cell_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e), col = id % COLS;
    row_t *r = &A->r[id / COLS];
    dd_drop();
    if (r->waiting == R_WRITE || !work_out(r) || !offered(&A->cur.caps, col) || dead(&A->cur.caps, &A->want, col)) return;
    list_t *l = calloc(1, sizeof *l);
    if (!l) return;
    choices(&A->cur.caps, &A->want, col, l);
    /* the one it has, told as its cell does; another than those offered, first */
    char now[48], t[(CHOICES + 1) * 28] = "";
    text_of(&A->cur.caps, &A->want, col, now, sizeof now);
    size_t o = 0, nl = strlen(now);
    int sel = -1, n = 0;
    for (int i = 0; i < l->n; ++i)
        if (!strncmp(l->t[i], now, nl) && (!l->t[i][nl] || l->t[i][nl] == ' ')) sel = i;
    if (sel < 0) {
        o = (size_t)snprintf(t, sizeof t, "%s", now);
        A->dd_v[n++] = r->pick[A->st][col];
        sel = 0;
    }
    for (int i = 0; i < l->n; ++i) {
        o += (size_t)snprintf(t + o, sizeof t - o, "%s%s", n ? "\n" : "", l->t[i]);
        A->dd_v[n++] = l->v[i];
    }
    free(l);
    lv_area_t c, p;
    lv_obj_get_coords(r->cell[col], &c);
    lv_obj_get_content_coords(A->panel, &p);
    lv_obj_t *d = A->dd = lv_dropdown_create(A->panel);
    lv_obj_add_flag(d, LV_OBJ_FLAG_FLOATING);
    lv_dropdown_set_options(d, t);
    lv_dropdown_set_selected(d, (uint32_t)sel);
    lv_obj_set_width(d, lv_area_get_width(&c));
    ui_dropdown_fit(d);
    ui_focus_style(d);
    lv_obj_update_layout(d);
    int x = c.x1 - p.x1, room = lv_area_get_width(&p) - lv_obj_get_width(d);
    lv_obj_set_pos(d, x > room ? room : x, c.y1 - p.y1);
    A->dd_row = id / COLS;
    A->dd_col = col;
    ui_popup_focus_add(d);
    ui_popup_focus_obj(d);
    lv_dropdown_open(d);
    lv_obj_add_event_cb(d, dd_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(d, dd_cb, LV_EVENT_CANCEL, NULL);
}

/* In the first row: to every camera, which keeps its own where it has no
 * such choice. */
static void all_cb(lv_event_t *e)
{
    int col = (int)(intptr_t)lv_event_get_user_data(e), i = (int)lv_dropdown_get_selected(A->all[col]);
    if (i <= 0) return;
    for (int k = 0; k < A->n; ++k) {
        A->r[k].pick[A->st][col] = A->all_v[col][i];
        A->r[k].bad = 0;
    }
    show();
}

static void tab_cb(lv_event_t *e)
{
    int st = (int)(intptr_t)lv_event_get_user_data(e);
    dd_drop();
    A->st = st;
    for (int i = 0; i < 2; ++i)
        if (i == st) lv_obj_add_state(A->tab[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(A->tab[i], LV_STATE_CHECKED);
    show();
}

/* ---- reading and writing --------------------------------------------------------------------- */

static void ask(row_t *r, int what, unsigned parts)
{
    /* a write's: as work_out had it, which A->want was made from */
    if (what == R_READ) CS()->get(r->ch, &A->cur);
    r->gen = A->cur.gen;
    if ((what == R_READ ? CS()->read(r->ch) : CS()->write(r->ch, parts, &A->cur.set, &A->want)) == 0) {
        r->waiting = what;
    } else if (what == R_WRITE) {
        r->bad = 1;
        snprintf(r->why, sizeof r->why, "%s", _("The camera is busy: try again"));
    }
}

/* What a write came to (as the camera's own page says it). */
static void written(row_t *r, const ui_cs_t *got)
{
    r->bad = -1;
    r->why[0] = 0;
    if (ui_camset_failed(got))
        snprintf(r->why, sizeof r->why, _("Not written: %s"), got->error[0] ? ui_tm(got->error) : _("the camera refused"));
    else if (got->n_refused)
        snprintf(r->why, sizeof r->why, "%s%s", _("The camera refused: "), ui_tm(got->refused[0]));
    else if (got->verified == 0 && got->mismatch[0])
        snprintf(r->why, sizeof r->why, _("%sIt reads back otherwise: %s"), "", got->mismatch);
    if (r->why[0]) r->bad = 1;
    else if (got->restarting) snprintf(r->why, sizeof r->why, "%s", _("The camera restarts now"));
    if (!ui_camset_failed(got))         /* what was chosen stays, to be tried again */
        for (int k = 0; k < 2 * COLS; ++k) r->pick[k / COLS][k % COLS] = NONE;
}

static void poll_cb(lv_timer_t *t)
{
    (void)t;
    int did = 0, writing = 0, bad = 0, good = 0;
    for (int i = 0; i < A->n; ++i) {
        row_t *r = &A->r[i];
        if (r->waiting) {
            CS()->get(r->ch, &A->cur);
            if (A->cur.state != UI_CS_BUSY && A->cur.gen != r->gen) {
                if (r->waiting == R_WRITE) written(r, &A->cur);
                r->waiting = R_IDLE;
                show_row(r);
                did = 1;
            }
        }
        writing += r->waiting == R_WRITE;
        bad += r->bad > 0;
        good += r->bad < 0;
    }
    if (!did) return;
    if (A->saving && !writing) {
        A->saving = 0;
        if (!bad) {
            ui_toast(UI_TOAST_OK, ui_tn(good, "Written to %d camera and read back", "Written to %d cameras and read back"), good);
            ui_popup_close();
            return;
        }
        ui_toast(UI_TOAST_WARN, ui_tn(bad, "%d camera did not take all of it", "%d cameras did not take all of it"), bad);
    }
    /* not under a list that is open */
    int open = A->dd != NULL;
    for (int k = 0; k < COLS; ++k) open |= lv_dropdown_is_open(A->all[k]);
    if (!open) show_all();
    show_state();
}

static void save_cb(lv_event_t *e)
{
    (void)e;
    if (A->saving) return;
    if (!ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, _("Changing a camera's settings needs the cameras permission"));
        return;
    }
    dd_drop();
    int n = 0, asked = 0, unread = 0;
    for (int i = 0; i < A->n; ++i) {
        row_t *r = &A->r[i];
        r->bad = 0;
        int known = work_out(r), picked = 0;
        for (int k = 0; k < 2 * COLS; ++k) picked |= r->pick[k / COLS][k % COLS] != NONE;
        if (!known && picked && r->waiting == R_READ) {     /* what it can do is not known yet: said, not left out in silence */
            r->bad = 1;
            snprintf(r->why, sizeof r->why, "%s", _("Not written: its settings are not read yet"));
            ++unread;
            continue;
        }
        unsigned parts = known ? parts_changed() : 0;
        if (!parts) continue;
        ask(r, R_WRITE, parts);
        asked += r->waiting == R_WRITE;
        ++n;
    }
    if (!n && unread) {
        ui_toast(UI_TOAST_WARN, ui_tn(unread, "%d camera did not take all of it", "%d cameras did not take all of it"), unread);
        show();
        return;
    }
    if (!n) {
        ui_toast(UI_TOAST_OK, "%s", _("Nothing changed"));
        return;
    }
    /* none taken: their rows say so, and Save can be tried again */
    if (asked) A->saving = A->wrote = 1;
    show();
}

static void cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static void gone_cb(lv_event_t *e)
{
    all_t *a = lv_event_get_user_data(e);
    lv_timer_delete(a->timer);
    if (A == a) A = NULL;
    if (a->closed) a->closed(a->wrote);
    free(a->r);
    free(a);
}

/* ---- the window --------------------------------------------------------------------------------- */

static lv_obj_t *line_of(lv_obj_t *parent, int gap)
{
    lv_obj_t *o = lv_obj_create(parent);
    ui_plain(o);
    lv_obj_set_size(o, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(o, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(o, gap, 0);
    return o;
}

static lv_obj_t *text(lv_obj_t *parent, const char *t, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(parent, t, VG_FONT_SM_LV, c);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
    lv_obj_set_width(l, w);
    return l;
}

#define CAM_W  UI_PX(150)
#define MARK_W UI_PX(22)
#define GAP    UI_PX(6)
#define ROW_H  UI_PX(28)

/* A table's line: the camera, a box per column, room for the mark. */
static lv_obj_t *table_line(lv_obj_t *parent, const char *cam, lv_obj_t *cell[COLS], int h)
{
    lv_obj_t *l = line_of(parent, GAP);
    lv_obj_set_style_pad_ver(l, LV_MAX(UI_PX(2), 2), 0);
    text(l, cam, CAM_W, UI_C(TEXT));
    for (int k = 0; k < COLS; ++k) {
        lv_obj_t *c = cell[k] = lv_obj_create(l);
        ui_plain(c);
        lv_obj_set_height(c, h);
        lv_obj_set_flex_grow(c, !A->light && k == C_RES ? 5 : 4);
    }
    return l;
}

void ui_camset_all_open(int light, const int *chans, int n, void (*closed)(int wrote))
{
    if (n <= 0 || !CS()) return;
    all_t *a = calloc(1, sizeof *a);
    row_t *rows = calloc((size_t)n, sizeof *rows);
    lv_obj_t *panel = a && rows ? ui_popup_open(NULL, 1440) : NULL;
    if (!panel) {
        free(a);
        free(rows);
        return;
    }
    A = a;
    a->light = light;
    a->n = n;
    a->r = rows;
    a->closed = closed;
    a->panel = panel;
    ui_popup_modal();                   /* a stray click does not throw the choices away */
    lv_obj_set_style_max_width(panel, LV_PCT(98), 0);
    lv_obj_set_style_pad_all(panel, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    lv_obj_add_event_cb(panel, gone_cb, LV_EVENT_DELETE, a);
    a->timer = lv_timer_create(poll_cb, POLL_MS, NULL);

    lv_obj_t *h = line_of(panel, VG_SPACE_MD);
    ui_ring_room(h);
    char t[96];
    snprintf(t, sizeof t, "%s: %s", light ? _("Light") : _("Encode"), _("All channels"));
    ui_label(h, t, VG_FONT_LG_LV, UI_C(TEXT));
    for (int i = 0; i < 2 && !light; ++i) {
        a->tab[i] = ui_btn(h, NULL, i ? _("Sub-stream") : _("Main stream"));
        lv_obj_add_event_cb(a->tab[i], tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        ui_popup_focus_add(a->tab[i]);
    }
    if (!light) lv_obj_add_state(a->tab[0], LV_STATE_CHECKED);
    a->state = ui_label(h, "", VG_FONT_SM_LV, UI_C(TEXT2));

    lv_obj_t *cell[COLS];
    lv_obj_t *l = table_line(panel, "", cell, 2 * lv_font_get_line_height(VG_FONT_SM_LV));
    for (int k = 0; k < COLS; ++k) {
        const char *w = light ? LIGHT[k] == L_MODE ? N_("Mode") : ui_camset_x_label(LIGHT[k]) : ENC_HEAD[k];
        lv_obj_t *t2 = ui_label(cell[k], _(w), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_label_set_long_mode(t2, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(t2, LV_PCT(100));
        lv_obj_align(t2, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }
    text(l, "", MARK_W, UI_C(TEXT2));
    l = table_line(panel, _("To all"), cell, VG_SIZE_BUTTON);
    for (int k = 0; k < COLS; ++k) {
        lv_obj_t *d = a->all[k] = lv_dropdown_create(cell[k]);
        lv_dropdown_set_options(d, "-");
        lv_obj_set_size(d, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_pad_ver(d, UI_PX(3), 0);
        lv_obj_set_style_pad_hor(d, UI_PX(6), 0);
        ui_focus_style(d);
        ui_popup_focus_add(d);
        lv_obj_add_event_cb(d, all_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)k);
    }
    text(l, "", MARK_W, UI_C(TEXT2));

    a->body = lv_obj_create(panel);
    ui_plain(a->body);
    lv_obj_set_size(a->body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(a->body, lv_display_get_vertical_resolution(NULL) * 58 / 100, 0);
    lv_obj_set_layout(a->body, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(a->body, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(a->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(a->body, LV_DIR_VER);
    for (int i = 0; i < n; ++i) {
        row_t *r = &rows[i];
        r->ch = chans[i];
        for (int k = 0; k < 2 * COLS; ++k) r->pick[k / COLS][k % COLS] = NONE;
        ui_chan_label(r->ch, t, sizeof t);
        l = table_line(a->body, t, r->cell, ROW_H);
        for (int k = 0; k < COLS; ++k) {
            lv_obj_t *c = r->cell[k];
            lv_obj_set_style_bg_color(c, UI_C(PANEL2), 0);
            lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, LV_STATE_DISABLED);
            lv_obj_set_style_radius(c, UI_PX(4), 0);
            lv_obj_set_style_pad_hor(c, UI_PX(6), 0);
            lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
            ui_focus_style(c);
            lv_obj_align(text(c, "", LV_PCT(100), UI_C(TEXT)), LV_ALIGN_LEFT_MID, 0, 0);
            lv_obj_add_event_cb(c, cell_cb, LV_EVENT_CLICKED, (void *)(intptr_t)(i * COLS + k));
        }
        r->mark = text(l, "", MARK_W, UI_C(TEXT2));
        ask(r, R_READ, 0);
    }
    ui_popup_focus(a->body, NULL, LV_GRIDNAV_CTRL_SCROLL_FIRST);

    a->note = ui_label(panel, "", VG_FONT_SM_LV, UI_C(WARN));
    lv_obj_set_width(a->note, LV_PCT(100));
    lv_label_set_long_mode(a->note, LV_LABEL_LONG_WRAP);
    lv_obj_t *foot = line_of(panel, VG_SPACE_MD);
    ui_ring_room(foot);
    lv_obj_set_flex_align(foot, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    a->cancel = ui_btn(foot, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(a->cancel, cancel_cb, LV_EVENT_CLICKED, NULL);
    a->save = ui_btn(foot, LV_SYMBOL_SAVE, TR(S_SAVE));
    ui_btn_accent(a->save);
    lv_obj_add_event_cb(a->save, save_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus_add(a->cancel);
    ui_popup_focus_add(a->save);
    show();
    ui_popup_focus_obj(a->all[0]);
    ui_popup_place(NULL);
}
