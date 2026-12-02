/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_cam_bridge.c — the camera settings page's model (ui_model.h,
 * ui_camset_t) over the core's camset.h: its worker's calls, and its
 * structures copied whole, the UI's having the same layout (checked
 * here, at compile time) so that neither side names the other's. */
#include <stddef.h>
#include <string.h>

#include "camset.h"
#include "log.h"
#include "ui_cam_bridge.h"

#define SAME(a, b) (sizeof(a) == sizeof(b))
#define EQ(a, b) ((int)(a) == (int)(b))
#define AT(a, b, f) (offsetof(a, f) == offsetof(b, f))
_Static_assert(EQ(UI_CS_STREAMS, CS_STREAMS) && EQ(UI_CS_RES_MAX, CS_RES_MAX) && EQ(UI_CS_NAME, CS_NAME_MAX) &&
               EQ(UI_CS_REFUSED, CS_REFUSED) && EQ(UI_CS_PART_IMAGE, CS_PART_IMAGE) && EQ(UI_CS_PART_ENC, CS_PART_ENC) &&
               EQ(UI_CS_PART_OSD, CS_PART_OSD) && EQ(UI_CS_READY, CS_READY) && EQ(UI_CS_ERROR, CS_ERROR) &&
               EQ(UI_DN_N, CS_DN_N) && EQ(UI_CODEC_N, CS_CODEC_N) && EQ(UI_RC_N, CS_RC_N) && EQ(UI_PROF_N, CS_PROF_N) &&
               EQ(UI_CSPOS_N, CS_POS_N) && EQ(UI_CSPOS_CUSTOM, CS_POS_CUSTOM),
               "ui_cs_t's constants follow camset.h");
_Static_assert(SAME(ui_range_t, cs_range_t) && SAME(ui_cs_image_caps_t, cs_image_caps_t) &&
               AT(ui_cs_image_caps_t, cs_image_caps_t, wdr_level) && AT(ui_cs_image_caps_t, cs_image_caps_t, wdr) &&
               SAME(ui_cs_image_t, cs_image_t) && AT(ui_cs_image_t, cs_image_t, daynight) &&
               AT(ui_cs_image_t, cs_image_t, wdr_level) && SAME(ui_cs_res_t, cs_res_t) &&
               SAME(ui_cs_stream_caps_t, cs_stream_caps_t) && AT(ui_cs_stream_caps_t, cs_stream_caps_t, fps) &&
               AT(ui_cs_stream_caps_t, cs_stream_caps_t, profiles) && SAME(ui_cs_stream_t, cs_stream_t) &&
               AT(ui_cs_stream_t, cs_stream_t, fps) && AT(ui_cs_stream_t, cs_stream_t, quality) &&
               SAME(ui_cs_osd_caps_t, cs_osd_caps_t) && SAME(ui_cs_osd_item_t, cs_osd_item_t) &&
               SAME(ui_cs_osd_t, cs_osd_t) && AT(ui_cs_osd_t, cs_osd_t, time) && SAME(ui_cs_caps_t, cs_caps_t) &&
               AT(ui_cs_caps_t, cs_caps_t, osd) && SAME(ui_cs_set_t, cs_set_t) && AT(ui_cs_set_t, cs_set_t, osd),
               "ui_cs_t's structures have camset.h's layout");

static int read_ui(int ch) { return cs_request_read(ch); }

static int write_ui(int ch, unsigned parts, const ui_cs_set_t *want)
{
    cs_set_t s;
    memcpy(&s, want, sizeof s);
    vg_log("camera settings: CAM%d: to be written, asked on the screen", ch + 1);
    return cs_request_write(ch, parts, &s);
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
    o->gen = i.gen;
}

static const ui_camset_t k_cs = { read_ui, write_ui, get_ui };

const ui_camset_t *ui_camset_model(void) { return &k_cs; }
