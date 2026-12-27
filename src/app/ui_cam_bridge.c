/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_cam_bridge.c — the camera settings page's model (ui_model.h,
 * ui_camset_t) over the core's camset.h: its worker's calls, and its
 * structures copied whole, the UI's having the same layout (checked
 * here, at compile time) so that neither side names the other's. */
#include <stddef.h>
#include <string.h>

#include "cam_maint.h"
#include "camset.h"
#include "log.h"
#include "ui_cam_bridge.h"

#define SAME(a, b) (sizeof(a) == sizeof(b))
#define EQ(a, b) ((int)(a) == (int)(b))
#define AT(a, b, f) (offsetof(a, f) == offsetof(b, f))
_Static_assert(EQ(UI_CS_STREAMS, CS_STREAMS) && EQ(UI_CS_RES_MAX, CS_RES_MAX) && EQ(UI_CS_NAME, CS_NAME_MAX) &&
               EQ(UI_CS_REFUSED, CS_REFUSED) && EQ(UI_CS_PART_IMAGE, CS_PART_IMAGE) && EQ(UI_CS_PART_ENC, CS_PART_ENC) &&
               EQ(UI_CS_PART_OSD, CS_PART_OSD) && EQ(UI_CS_PART_LIGHT, CS_PART_LIGHT) &&
               EQ(UI_CS_PART_PARAM, CS_PART_PARAM) && EQ(UI_CS_PART_MASKS, CS_PART_MASKS) &&
               EQ(UI_CS_PART_ROI, CS_PART_ROI) && EQ(UI_CS_PART_TEXTS, CS_PART_TEXTS) && EQ(UI_CS_AREAS, CS_AREAS) &&
               EQ(UI_CS_COORD, CS_COORD) && EQ(UI_CS_TEXTS, CS_TEXTS_MAX) && EQ(UI_CSX_N, CS_X_N) && EQ(UI_CSX_LIGHTS, CS_X_LIGHTS) && EQ(UI_CSX_DN_LEVEL, CS_X_DN_LEVEL) &&
               EQ(UI_CSX_GAIN, CS_X_GAIN) && EQ(UI_CSX_DEFOG, CS_X_DEFOG) && EQ(UI_CS_SHUTTERS, CS_SHUTTERS) && EQ(UI_CS_READY, CS_READY) && EQ(UI_CS_ERROR, CS_ERROR) &&
               EQ(UI_DN_N, CS_DN_N) && EQ(UI_CODEC_N, CS_CODEC_N) && EQ(UI_CODEC_H265PP, CS_CODEC_H265PP) && EQ(UI_CS_EN_SET, CS_EN_SET) && EQ(UI_RC_N, CS_RC_N) && EQ(UI_PROF_N, CS_PROF_N) &&
               EQ(UI_CSPOS_N, CS_POS_N) && EQ(UI_CSPOS_CUSTOM, CS_POS_CUSTOM),
               "ui_cs_t's constants follow camset.h");
_Static_assert(SAME(ui_range_t, cs_range_t) && SAME(ui_cs_image_caps_t, cs_image_caps_t) &&
               AT(ui_cs_image_caps_t, cs_image_caps_t, wdr_level) && AT(ui_cs_image_caps_t, cs_image_caps_t, wdr) &&
               SAME(ui_cs_image_t, cs_image_t) && AT(ui_cs_image_t, cs_image_t, daynight) &&
               AT(ui_cs_image_t, cs_image_t, wdr_level) && SAME(ui_cs_res_t, cs_res_t) &&
               SAME(ui_cs_stream_caps_t, cs_stream_caps_t) && AT(ui_cs_stream_caps_t, cs_stream_caps_t, fps) &&
               AT(ui_cs_stream_caps_t, cs_stream_caps_t, with_main) && AT(ui_cs_stream_t, cs_stream_t, codec) &&
               AT(ui_cs_caps_t, cs_caps_t, power) && AT(ui_cs_caps_t, cs_caps_t, vbr_fps) &&
               AT(ui_cs_stream_caps_t, cs_stream_caps_t, profiles) && SAME(ui_cs_stream_t, cs_stream_t) &&
               AT(ui_cs_stream_t, cs_stream_t, fps) && AT(ui_cs_stream_t, cs_stream_t, quality) &&
               SAME(ui_cs_osd_caps_t, cs_osd_caps_t) && SAME(ui_cs_osd_item_t, cs_osd_item_t) &&
               SAME(ui_cs_osd_t, cs_osd_t) && AT(ui_cs_osd_t, cs_osd_t, time) && SAME(ui_cs_caps_t, cs_caps_t) &&
               AT(ui_cs_caps_t, cs_caps_t, osd) && SAME(ui_cs_set_t, cs_set_t) && AT(ui_cs_set_t, cs_set_t, osd) &&
               SAME(ui_cs_x_caps_t, cs_x_caps_t) && AT(ui_cs_x_caps_t, cs_x_caps_t, shutter) && AT(ui_cs_caps_t, cs_caps_t, x) &&
               AT(ui_cs_set_t, cs_set_t, x) && SAME(ui_cs_texts_caps_t, cs_texts_caps_t) && SAME(ui_cs_texts_t, cs_texts_t) &&
               SAME(ui_cs_areas_caps_t, cs_areas_caps_t) && SAME(ui_cs_area_t, cs_area_t) && SAME(ui_cs_areas_t, cs_areas_t) &&
               AT(ui_cs_area_t, cs_area_t, level) && AT(ui_cs_caps_t, cs_caps_t, masks) && AT(ui_cs_caps_t, cs_caps_t, roi) &&
               AT(ui_cs_caps_t, cs_caps_t, texts) && AT(ui_cs_set_t, cs_set_t, masks) && AT(ui_cs_set_t, cs_set_t, roi) &&
               AT(ui_cs_set_t, cs_set_t, texts) && sizeof(((ui_cs_t *)0)->backend) == sizeof(((cs_info_t *)0)->backend),
               "ui_cs_t's structures have camset.h's layout");

_Static_assert(SAME(ui_cm_t, cm_result_t) && AT(ui_cm_t, cm_result_t, state) && AT(ui_cm_t, cm_result_t, info) &&
               AT(ui_cm_t, cm_result_t, update) && AT(ui_cm_t, cm_result_t, n_log) && SAME(ui_cm_info_t, cm_info_t) &&
               AT(ui_cm_info_t, cm_info_t, time) && AT(ui_cm_info_t, cm_info_t, run_min) && SAME(ui_cm_log_t, cm_log_t) &&
               AT(ui_cm_log_t, cm_log_t, text) && SAME(ui_cm_update_t, cm_update_t) &&
               AT(ui_cm_update_t, cm_update_t, size) && EQ(UI_CM_REBOOT, CM_REBOOT) && EQ(UI_CM_DEFAULTS, CM_DEFAULTS) && EQ(UI_CM_FAILED, CM_FAILED),
               "ui_cm_t's structures have cam_maint.h's layout");

static int read_ui(int ch) { return cs_request_read(ch); }

static int write_ui(int ch, unsigned parts, const ui_cs_set_t *base, const ui_cs_set_t *want)
{
    cs_set_t b, s;
    memcpy(&b, base, sizeof b);
    memcpy(&s, want, sizeof s);
    vg_log("camera settings: CAM%d: to be written, asked on the screen", ch + 1);
    return cs_request_write(ch, parts, &b, &s);
}

static void get_ui(int ch, ui_cs_t *o)
{
    cs_info_t i;
    cs_poll(ch, &i);
    memset(o, 0, sizeof *o);
    o->state = (int)i.state;
    memcpy(o->backend, i.backend, sizeof o->backend);
    memcpy(&o->caps, &i.caps, sizeof o->caps);
    memcpy(&o->set, &i.set, sizeof o->set);
    memcpy(o->error, i.error, sizeof o->error);
    o->written = i.written;
    o->n_refused = i.n_refused;
    memcpy(o->refused, i.refused, sizeof o->refused);
    o->verified = i.verified;
    memcpy(o->mismatch, i.mismatch, sizeof o->mismatch);
    o->restarting = i.restarting;
    o->gen = i.gen;
}

static void maint_get_ui(ui_cm_t *o)
{
    cm_result_t r;
    cm_poll(&r);
    memcpy(o, &r, sizeof *o);
}

static int maint_log_ui(int from, ui_cm_log_t *out, int max)
{
    cm_log_t l;
    int n = 0;
    for (; n < max && cm_poll_log(from + n, &l, 1) == 1; ++n) memcpy(&out[n], &l, sizeof l);
    return n;
}

/* The encoding's rules: the core's, on its own copies of the structures. */
typedef struct {
    cs_caps_t c;
    cs_set_t  s;
} pair_t;

static pair_t core_of(const ui_cs_caps_t *c, const ui_cs_set_t *s)
{
    pair_t p;
    memcpy(&p.c, c, sizeof p.c);
    memcpy(&p.s, s, sizeof p.s);
    return p;
}

static int fps_max_ui(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st)
{
    pair_t p = core_of(c, s);
    return cs_fps_max(&p.c, &p.s, st);
}

static unsigned res_ok_ui(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st)
{
    pair_t p = core_of(c, s);
    return cs_res_ok(&p.c, &p.s, st);
}

static unsigned codec_profiles_ui(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st)
{
    int v = s->stream[st].codec;
    return v >= 0 && v < UI_CODEC_N ? c->stream[st].profiles[cs_codec_base(v)] : 0;
}

static int rate_by_quality_ui(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st)
{
    pair_t p = core_of(c, s);
    return cs_vbr_fixed(&p.c, st, &p.s.stream[st]);
}

static void fit_ui(const ui_cs_caps_t *c, const ui_cs_set_t *cur, ui_cs_set_t *s, int st)
{
    pair_t p = core_of(c, s);
    cs_set_t was;
    memcpy(&was, cur, sizeof was);
    cs_enc_fit(&p.c, &was, &p.s, st);
    memcpy(s, &p.s, sizeof *s);
}

static const ui_camset_t k_cs = { read_ui, write_ui, get_ui, fps_max_ui, res_ok_ui, codec_profiles_ui, rate_by_quality_ui,
                                  fit_ui, cm_request, maint_get_ui, maint_log_ui, cm_forget };

const ui_camset_t *ui_camset_model(void) { return &k_cs; }
