/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_detect.c — the cameras' detection settings (detect.h): ONVIF's
 * ActiveCells (PackBits in base64, against what an XM camera answered),
 * XM's Detect configuration read and written back, ONVIF's analytics
 * answers read and the requests built from them, the checks, the API's
 * JSON, and the channels' calls with a fake backend: a camera that takes
 * the settings, one that answers OK and keeps its own, the UI's worker. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cam_url.h"
#include "cJSON.h"
#include "detect.h"
#include "disc_ops.h"
#include "hal_capture.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ---- ActiveCells -------------------------------------------------------------------------- */

static void test_cells(void)
{
    uint32_t g[DET_GRID_MAX];
    /* An XM camera's answers (22 x 18): no cell, every cell, the top row. */
    CHECK(det_cells_decode("zwA=", 22, 18, g) == 0, "zwA= decodes");
    int any = 0;
    for (int r = 0; r < 18; ++r) any |= g[r] != 0;
    CHECK(!any, "zwA=: no cell");
    CHECK(det_cells_decode("0P8A8A==", 22, 18, g) == 0, "0P8A8A== decodes");
    int all = 1;
    for (int r = 0; r < 18; ++r) all &= g[r] == 0x3FFFFF;
    CHECK(all, "0P8A8A==: every cell (row 0 %#x)", (unsigned)g[0]);
    CHECK(det_cells_decode("//8A/NIA", 22, 18, g) == 0 && g[0] == 0x3FFFFF && g[1] == 0 && g[17] == 0,
          "//8A/NIA: the top row only (%#x %#x)", (unsigned)g[0], (unsigned)g[1]);

    /* What vigil writes is what the camera itself would. */
    char b[128];
    memset(g, 0, sizeof g);
    CHECK(det_cells_encode(g, 22, 18, b, sizeof b) >= 0 && !strcmp(b, "zwA="), "no cell -> zwA= (%s)", b);
    for (int r = 0; r < 18; ++r) g[r] = 0x3FFFFF;
    CHECK(det_cells_encode(g, 22, 18, b, sizeof b) >= 0 && !strcmp(b, "0P8A8A=="), "all -> 0P8A8A== (%s)", b);

    /* Round trips of odd shapes. */
    srand(7);
    for (int t = 0; t < 50; ++t) {
        int cols = 1 + rand() % 32, rows = 1 + rand() % 24;
        uint32_t in[DET_GRID_MAX] = { 0 }, out[DET_GRID_MAX] = { 0 };
        uint32_t mask = cols == 32 ? 0xFFFFFFFFu : (1u << cols) - 1;
        for (int r = 0; r < rows; ++r) in[r] = (t % 3 ? (uint32_t)rand() * 2654435761u : (r & 1 ? 0 : 0xFFFFFFFFu)) & mask;
        char enc[2048];
        int ok = det_cells_encode(in, cols, rows, enc, sizeof enc) >= 0 && det_cells_decode(enc, cols, rows, out) == 0 &&
                 !memcmp(in, out, sizeof in);
        CHECK(ok, "cells %dx%d round trip", cols, rows);
    }
    uint8_t raw[300], pk[400], back[300];
    for (int i = 0; i < 300; ++i) raw[i] = (uint8_t)(i < 140 ? 0xAA : i < 200 ? i : 0);
    size_t n = det_packbits(raw, sizeof raw, pk, sizeof pk);
    CHECK(n > 0 && det_unpackbits(pk, n, back, sizeof back) == 300 && !memcmp(raw, back, 300), "PackBits round trip");
}

/* ---- NETIP ------------------------------------------------------------------------------- */

static const char k_xm_motion[] =
    "[{\"Enable\": true, \"Level\": 3, \"Region\": [\"0x003FFFFF\", \"0x00000003\", \"0x0\", \"0x0\", \"0x0\", \"0x0\","
    " \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0x0\", \"0xFFFFFFFF\"],"
    " \"EventHandler\": {\"RecordEnable\": true, \"TimeSection\": [[\"1 00:00:00-24:00:00\"]]}}]";
static const char k_xm_human[] =
    "[{\"Enable\": false, \"Sensitivity\": 2, \"ShowRule\": 1, \"PedRule\": ["
    "{\"Enable\": true, \"RuleType\": 0, \"RuleLine\": {\"AlarmDirect\": 1, \"Pts\": {\"StartX\": 0, \"StartY\": 4096,"
    " \"StopX\": 8191, \"StopY\": 4096}}, \"RuleRegion\": {\"AlarmDirect\": 0, \"PtsNum\": 0, \"Pts\": []}},"
    "{\"Enable\": true, \"RuleType\": 1, \"RuleLine\": {\"AlarmDirect\": 0, \"Pts\": {\"StartX\": 0, \"StartY\": 0,"
    " \"StopX\": 0, \"StopY\": 0}}, \"RuleRegion\": {\"AlarmDirect\": 0, \"PtsNum\": 4, \"Pts\": [{\"X\": 2048, \"Y\": 2048},"
    " {\"X\": 6144, \"Y\": 2048}, {\"X\": 6144, \"Y\": 6144}, {\"X\": 2048, \"Y\": 6144}]}},"
    "{\"Enable\": false, \"RuleType\": 0, \"RuleLine\": {\"AlarmDirect\": 0, \"Pts\": {\"StartX\": 0, \"StartY\": 0,"
    " \"StopX\": 0, \"StopY\": 0}}, \"RuleRegion\": {\"AlarmDirect\": 0, \"PtsNum\": 0, \"Pts\": []}},"
    "{\"Enable\": false, \"RuleType\": 0, \"RuleLine\": {\"AlarmDirect\": 0, \"Pts\": {\"StartX\": 0, \"StartY\": 0,"
    " \"StopX\": 0, \"StopY\": 0}}, \"RuleRegion\": {\"AlarmDirect\": 0, \"PtsNum\": 0, \"Pts\": []}}]}]";
static const char k_xm_fn[] =
    "{\"AlarmFunction\": {\"MotionDetect\": true, \"HumanDection\": true, \"PEAInHumanPed\": true, \"BlindDetect\": true}}";

static void test_netip(void)
{
    cJSON *m = cJSON_Parse(k_xm_motion), *h = cJSON_Parse(k_xm_human), *fn = cJSON_Parse(k_xm_fn);
    CHECK(m && h && fn, "samples parse");
    det_caps_t c;
    det_set_t s;
    det_netip_parse(cJSON_GetArrayItem(m, 0), cJSON_GetArrayItem(h, 0), NULL, NULL,
                    cJSON_GetObjectItem(fn, "AlarmFunction"), &c, &s);
    CHECK(c.supported == (CH_EV_MOTION | CH_EV_HUMAN | CH_EV_LINE | CH_EV_INTRUSION), "supported %#x", c.supported);
    CHECK(c.switchable == c.supported, "all of them switchable");
    CHECK(c.sensitive == (CH_EV_MOTION | CH_EV_HUMAN) && c.sens_step[0] == 20 && c.sens_step[1] == 50,
          "sensitivities: motion in 20s, human in 50s");
    CHECK(s.enabled == (CH_EV_MOTION | CH_EV_LINE | CH_EV_INTRUSION), "motion on, human off, its rules on (%#x)",
          s.enabled);
    CHECK(s.sens[0] == 40 && s.sens[1] == 50, "Level 3 -> 40, Sensitivity 2 -> 50 (%d %d)", s.sens[0], s.sens[1]);
    CHECK(c.cols == 22 && c.rows == 18 && s.grid[0] == 0x3FFFFF && s.grid[1] == 3 && s.grid[17] == 0x3FFFFF,
          "the grid: 22 x 18, cut to 22 columns");
    CHECK(s.n_lines == 1 && s.lines[0].a.x == 0 && s.lines[0].a.y == 5000 && s.lines[0].b.x > 9990 &&
              s.lines[0].dir == DET_DIR_AB, "the line, start to stop");
    CHECK(s.n_fields == 1 && s.fields[0].n == 4 && s.fields[0].p[0].x == 2500 && s.fields[0].p[2].y == 7500,
          "the area");
    CHECK(c.max_shapes == 4 && c.max_lines == 4 && c.max_fields == 4, "four PedRule slots");

    /* Written: new grid, sensitivity, two lines, no field, human on. */
    det_set_t w = s;
    w.enabled |= CH_EV_HUMAN;
    w.sens[0] = 100;
    w.grid[0] = 1;
    w.grid[5] = 0x200001;
    w.n_lines = 2;
    w.lines[1] = (det_line_t){ { 1000, 1000 }, { 1000, 9000 }, DET_DIR_BA };
    w.n_fields = 0;
    char why[160];
    CHECK(det_check(&c, &s, &w, why, sizeof why) == 0, "a good change passes (%s)", why);
    cJSON *eh = cJSON_Duplicate(cJSON_GetObjectItem(cJSON_GetArrayItem(m, 0), "EventHandler"), 1);
    det_netip_apply(cJSON_GetArrayItem(m, 0), cJSON_GetArrayItem(h, 0), NULL, NULL, &c, &w);
    const cJSON *m0 = cJSON_GetArrayItem(m, 0), *h0 = cJSON_GetArrayItem(h, 0);
    CHECK(cJSON_GetObjectItem(m0, "Level")->valueint == 6, "Level 6");
    CHECK(!strcmp(cJSON_GetArrayItem(cJSON_GetObjectItem(m0, "Region"), 5)->valuestring, "0x00200001"),
          "the row as XM writes it");
    CHECK(cJSON_Compare(eh, cJSON_GetObjectItem(m0, "EventHandler"), 1), "the EventHandler as it was");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(h0, "Enable")), "human on");
    const cJSON *rules = cJSON_GetObjectItem(h0, "PedRule");
    const cJSON *r1 = cJSON_GetArrayItem(rules, 1);
    CHECK(cJSON_GetObjectItem(r1, "RuleType")->valueint == 0 &&
              cJSON_GetObjectItem(cJSON_GetObjectItem(r1, "RuleLine"), "AlarmDirect")->valueint == 2,
          "slot 2 is the second line, the other way");
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(rules, 2), "Enable")), "slot 3 off");
    det_caps_t c2;
    det_set_t back;
    det_netip_parse(m0, h0, NULL, NULL, cJSON_GetObjectItem(fn, "AlarmFunction"), &c2, &back);
    char diff[160];
    CHECK(det_diff(&c2, &w, &back, diff, sizeof diff) == 0, "read back as written (%s)", diff);
    cJSON_Delete(eh);

    /* Its siren, light and traces: what its abilities say, the fields' own types kept. */
    {
        cJSON *mo = cJSON_Parse("{\"EventHandler\": {\"TipEnable\": true, \"VoiceEnable\": false, \"VoiceType\": 520, "
                                "\"VoiceTipInterval\": 5, \"MessageEnable\": true}}");
        cJSON *hu = cJSON_Parse("{\"ShowTrack\": 0, \"PedRule\": [{}]}"), *he = cJSON_Parse("{\"ShowTrack\": 0, \"PedRule\": []}");
        cJSON *of = cJSON_Parse("{\"SupportAlarmVoiceTips\": true, \"SupportAlarmVoiceTipInterval\": true, "
                                "\"SupportAlarmLinkLight\": true}");
        cJSON *vo = cJSON_Parse("{\"VoiceTip\": [{\"VoiceEnum\": 520, \"VoiceText\": \"Please leave \"}, {\"VoiceEnum\": 529, "
                                "\"VoiceText\": \"Howl\"}, {\"VoiceText\": \"no number\"}, 7]}");
        det_caps_t a;
        det_set_t x;
        memset(&a, 0, sizeof a);
        memset(&x, 0, sizeof x);
        det_netip_parse_alarm(mo, he, NULL, vo, &a, &x);
        CHECK(!a.siren && !a.light && !a.n_sounds && !a.traces, "no ability: nothing, though the fields are there");
        det_netip_parse_alarm(mo, hu, of, vo, &a, &x);
        CHECK(a.siren && a.light && a.repeat && a.traces && a.n_sounds == 2 && !strcmp(a.sounds[0].name, "Please leave") &&
                  !x.alarm.siren && x.alarm.light && x.alarm.repeat == 5 && x.alarm.sound == 520, "all four, two sounds");
        det_set_t y = x;
        y.alarm = (det_alarm_t){ 1, 529, 9999, 0, 1 };
        char wy[160];
        CHECK(det_check(&a, &x, &y, wy, sizeof wy) == 1 && y.alarm.repeat == DET_REPEAT_MAX, "the repeat in its range (%s)", wy);
        det_netip_apply_alarm(mo, hu, &a, &x.alarm, &y.alarm);
        const cJSON *eh2 = cJSON_GetObjectItem(mo, "EventHandler");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(eh2, "VoiceEnable")) && cJSON_IsFalse(cJSON_GetObjectItem(eh2, "TipEnable")) &&
                  cJSON_GetObjectItem(eh2, "VoiceType")->valueint == 529 && cJSON_IsTrue(cJSON_GetObjectItem(eh2, "MessageEnable")) &&
                  cJSON_IsNumber(cJSON_GetObjectItem(hu, "ShowTrack")) && cJSON_GetObjectItem(hu, "ShowTrack")->valueint == 1,
              "written, a number still a number");
        CHECK(det_diff(&a, &y, &x, wy, sizeof wy) == 5, "each told when it reads back otherwise (%s)", wy);
        y.alarm.sound = 1;
        CHECK(det_check(&a, &x, &y, wy, sizeof wy) == -1, "a sound it lacks: refused (%s)", wy);
        cJSON *js = det_set_json(&a, &x);
        cJSON_ReplaceItemInObject(js, "traces", cJSON_CreateBool(1));
        cJSON_ReplaceItemInObject(cJSON_GetObjectItem(js, "alarm"), "siren", cJSON_CreateBool(1));
        CHECK(det_set_from_json(js, &a, &x, wy, sizeof wy) == 0 && x.alarm.siren && x.alarm.traces && x.alarm.sound == 520, "through JSON (%s)", wy);
        cJSON_ReplaceItemInObject(js, "traces", cJSON_CreateNumber(1));
        CHECK(det_set_from_json(js, &a, &x, wy, sizeof wy) == -1, "traces 1: refused (%s)", wy);
        cJSON_Delete(js);
        cJSON_Delete(mo);
        cJSON_Delete(hu);
        cJSON_Delete(he);
        cJSON_Delete(of);
        cJSON_Delete(vo);
    }

    /* A camera that says it has no motion detection, and one with no PedRule. */
    cJSON *nofn = cJSON_Parse("{\"MotionDetect\": false}");
    det_netip_parse(m0, NULL, NULL, NULL, nofn, &c2, &back);
    CHECK(c2.supported == 0, "AlarmFunction MotionDetect false: nothing");
    det_netip_parse(NULL, NULL, cJSON_Parse("{\"Enable\": true}"), cJSON_Parse("{\"Enable\": false}"), NULL, &c2, &back);
    CHECK(c2.supported == (CH_EV_FACE | CH_EV_VEHICLE) && back.enabled == CH_EV_FACE && c2.cols == 0 &&
              c2.max_lines == 0, "faces on, cars off, no grid, no lines");
    cJSON_Delete(nofn);

    /* OpenIPC's: Detect.* answered for every kind, the flags say which it has. */
    cJSON *off = cJSON_Parse("{\"Enable\": false}");
    static const struct { const char *fn; unsigned want; } k_fn[] = {
        { "{\"HumanDection\": false, \"FaceDetect\": false, \"CarShapeDetection\": false}", 0 },
        { "{\"HumanDection\": true, \"FaceDetect\": false, \"CarShapeDetection\": true}", CH_EV_HUMAN | CH_EV_VEHICLE },
        /* XM's: the older flag off, the newer on */
        { "{\"HumanDection\": false, \"HumanPedDetection\": true, \"FaceDetect\": true}",
          CH_EV_HUMAN | CH_EV_FACE | CH_EV_VEHICLE },
    };
    for (size_t i = 0; i < sizeof k_fn / sizeof k_fn[0]; ++i) {
        cJSON *f = cJSON_Parse(k_fn[i].fn);
        det_netip_parse(NULL, off, off, off, f, &c2, &back);
        CHECK(c2.supported == k_fn[i].want, "the kinds AlarmFunction says it has: %s (%#x)", k_fn[i].fn, c2.supported);
        cJSON_Delete(f);
    }
    cJSON_Delete(off);
    cJSON_Delete(m);
    cJSON_Delete(h);
    cJSON_Delete(fn);
}

/* ---- ONVIF -------------------------------------------------------------------------------- */

static const char k_profiles[] =
    "<s:Envelope><s:Body><trt:GetProfilesResponse><trt:Profiles token=\"000\" fixed=\"true\"><tt:Name>main</tt:Name>"
    "<tt:VideoSourceConfiguration token=\"vs\"><tt:SourceToken>src</tt:SourceToken></tt:VideoSourceConfiguration>"
    "<tt:VideoAnalyticsConfiguration token=\"VAC_1\"><tt:Name>va</tt:Name></tt:VideoAnalyticsConfiguration>"
    "</trt:Profiles></trt:GetProfilesResponse></s:Body></s:Envelope>";
static const char k_supported[] =
    "<tan:GetSupportedRulesResponse><tan:SupportedRules>"
    "<tt:RuleDescription Name=\"tt:CellMotionDetector\"><tt:Parameters/></tt:RuleDescription>"
    "<tt:RuleDescription Name=\"tt:LineDetector\" maxInstances=\"2\"><tt:Parameters>"
    "<tt:ElementItemDescription Name=\"Segments\" Type=\"tt:Polyline\"/></tt:Parameters></tt:RuleDescription>"
    "<tt:RuleDescription Name=\"tt:FieldDetector\"><tt:Parameters/></tt:RuleDescription>"
    "<tt:RuleDescription Name=\"hikxsd:HumanDetector\"/>"
    "</tan:SupportedRules></tan:GetSupportedRulesResponse>";
static const char k_modules[] =
    "<tan:GetAnalyticsModulesResponse><tan:AnalyticsModule Name=\"MyCellMotionModule\" Type=\"tt:CellMotionEngine\">"
    "<tt:Parameters><tt:SimpleItem Name=\"Sensitivity\" Value=\"60\"/><tt:ElementItem Name=\"Layout\">"
    "<tt:CellLayout Columns=\"22\" Rows=\"18\"><tt:Transformation><tt:Translate x=\"-1.0\" y=\"-1.0\"/>"
    "<tt:Scale x=\"0.090909\" y=\"0.111111\"/></tt:Transformation></tt:CellLayout></tt:ElementItem></tt:Parameters>"
    "</tan:AnalyticsModule></tan:GetAnalyticsModulesResponse>";
static const char k_rules[] =
    "<tan:GetRulesResponse>"
    "<tan:Rule Name=\"MyMotionDetectorRule\" Type=\"tt:CellMotionDetector\"><tt:Parameters>"
    "<tt:SimpleItem Name=\"MinCount\" Value=\"5\"/><tt:SimpleItem Name=\"AlarmOnDelay\" Value=\"100\"/>"
    "<tt:SimpleItem Name=\"AlarmOffDelay\" Value=\"100\"/><tt:SimpleItem Name=\"ActiveCells\" Value=\"//8A/NIA\"/>"
    "</tt:Parameters></tan:Rule>"
    "<tan:Rule Name=\"Door\" Type=\"tt:LineDetector\"><tt:Parameters><tt:ElementItem Name=\"Segments\"><tt:Polyline>"
    "<tt:Point x=\"-1\" y=\"0\"/><tt:Point x=\"1\" y=\"0\"/></tt:Polyline></tt:ElementItem></tt:Parameters></tan:Rule>"
    "<tan:Rule Name=\"Yard\" Type=\"tt:FieldDetector\"><tt:Parameters><tt:ElementItem Name=\"Field\"><tt:Polygon>"
    "<tt:Point x=\"-0.5\" y=\"0.5\"/><tt:Point x=\"0.5\" y=\"0.5\"/><tt:Point x=\"0\" y=\"-0.5\"/></tt:Polygon>"
    "</tt:ElementItem></tt:Parameters></tan:Rule>"
    "</tan:GetRulesResponse>";

/* A camera as they come: every slot filled, the first alone on. */
static void test_netip_slots(void)
{
#define PTS "\"Pts\": {\"StartX\": 100, \"StartY\": 100, \"StopX\": 8100, \"StopY\": 8100}"
#define SLOT(en) "{\"Enable\": " en ", \"RuleType\": 1, \"RuleLine\": {\"AlarmDirect\": 2, " PTS "}, \"RuleRegion\": " \
    "{\"AlarmDirect\": 2, \"PtsNum\": 4, \"Pts\": [{\"X\": 100, \"Y\": 100}, {\"X\": 8100, \"Y\": 100}, " \
    "{\"X\": 8100, \"Y\": 8191}, {\"X\": 101, \"Y\": 8100}]}}"
    cJSON *h = cJSON_Parse("{\"Enable\": 0, \"Sensitivity\": 1, \"ShowTrack\": 0, \"PedRule\": [" SLOT("true") "," SLOT("false")
                           "," SLOT("false") "," SLOT("false") "]}");
    cJSON *m = cJSON_Parse("{\"Enable\": 1, \"Level\": 3, \"Region\": [\"0x3fffff\", \"0xffffffff\"]}");
    cJSON *h0 = cJSON_Duplicate(h, 1), *m0 = cJSON_Duplicate(m, 1);
    CHECK(h && m, "the samples parse");
    det_caps_t c;
    det_set_t s, w;
    det_netip_parse(m, h, NULL, NULL, NULL, &c, &s);
    CHECK(s.n_fields == 1 && s.n_lines == 0 && (s.enabled & CH_EV_INTRUSION), "the one that is on (%d)", s.n_fields);
    det_netip_apply(m, h, NULL, NULL, &c, &s);
    CHECK(cJSON_Compare(h, h0, 1) && cJSON_Compare(m, m0, 1), "nothing changed: nothing written, to the last unit");

    w = s;
    w.enabled &= ~(unsigned)CH_EV_INTRUSION;
    det_netip_apply(m, h, NULL, NULL, &c, &w);
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(cJSON_GetObjectItem(h0, "PedRule"), 0), "Enable", cJSON_CreateFalse());
    CHECK(cJSON_Compare(h, h0, 1), "off: its switch alone");
    det_netip_parse(m, h, NULL, NULL, NULL, &c, &s);
    CHECK(s.n_fields == 1 && !(s.enabled & CH_EV_INTRUSION), "off, it is still there, the same four once");
    s.enabled |= CH_EV_INTRUSION;
    det_netip_apply(m, h, NULL, NULL, &c, &s);
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(cJSON_GetObjectItem(h0, "PedRule"), 0), "Enable", cJSON_CreateTrue());
    CHECK(cJSON_Compare(h, h0, 1), "on again: that one alone");

    s.fields[0].p[0].x = 2500;
    det_netip_apply(m, h, NULL, NULL, &c, &s);
    for (int k = 1; k < 4; ++k)
        CHECK(cJSON_Compare(cJSON_GetArrayItem(cJSON_GetObjectItem(h, "PedRule"), k),
                            cJSON_GetArrayItem(cJSON_GetObjectItem(h0, "PedRule"), k), 1), "slot %d, off and not listed: as it was", k);
    /* A second: over one that is off, the others as they were; taken out
     * again, the first stays where it is. */
    cJSON *h2 = cJSON_Duplicate(h, 1);
    det_set_t two = s;
    two.fields[two.n_fields++] = (det_field_t){ 3, { { 100, 100 }, { 900, 100 }, { 500, 800 } } };
    det_netip_apply(m, h2, NULL, NULL, &c, &two);
    det_netip_parse(m, h2, NULL, NULL, NULL, &c, &w);
    CHECK(w.n_fields == 2 && w.fields[0].p[0].x == 2500 && w.fields[1].n == 3 && !det_diff(&c, &two, &w, NULL, 0) &&
              cJSON_Compare(cJSON_GetArrayItem(cJSON_GetObjectItem(h2, "PedRule"), 3),
                            cJSON_GetArrayItem(cJSON_GetObjectItem(h0, "PedRule"), 3), 1), "a second area: one slot taken (%d)", w.n_fields);
    /* Switched off, a camera lists its unused rules too: still as asked. */
    two.enabled &= ~(unsigned)CH_EV_INTRUSION;
    det_netip_apply(m, h2, NULL, NULL, &c, &two);
    det_netip_parse(m, h2, NULL, NULL, NULL, &c, &w);
    CHECK(w.n_fields == 3 && !det_diff(&c, &two, &w, NULL, 0), "switched off: verified, more listed (%d)", w.n_fields);
    cJSON_Delete(h2);
    const cJSON *r = cJSON_GetArrayItem(cJSON_GetObjectItem(h, "PedRule"), 0);
    CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "RuleLine"), "Pts"), "StopX")->valueint == 8100,
          "an area moved: its slot's line stays");
    det_netip_parse(m, h, NULL, NULL, NULL, &c, &w);
    CHECK(w.n_fields == 1 && w.fields[0].p[0].x == 2500 && w.fields[0].p[3].x == s.fields[0].p[3].x, "and reads back");
    for (int u = 0, bad = 0; u < 8192; ++u) {
        char t[256];
        snprintf(t, sizeof t, "{\"PedRule\": [{\"Enable\": true, \"RuleType\": 0, \"RuleLine\": {\"Pts\": {\"StartX\": %d, "
                 "\"StartY\": 0, \"StopX\": 9, \"StopY\": 50}}}]}", u);
        cJSON *x = cJSON_Parse(t);
        det_netip_parse(NULL, x, NULL, NULL, NULL, &c, &s);
        s.lines[0].b.y = 5000;
        det_netip_apply(NULL, x, NULL, NULL, &c, &s);
        r = cJSON_GetArrayItem(cJSON_GetObjectItem(x, "PedRule"), 0);
        bad += cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "RuleLine"), "Pts"), "StartX")->valueint != u;
        cJSON_Delete(x);
        if (u == 8191) CHECK(!bad, "every coordinate written back as it was (%d not)", bad);
    }
    cJSON_Delete(h);
    cJSON_Delete(h0);
    cJSON_Delete(m);
    cJSON_Delete(m0);
#undef SLOT
#undef PTS
}

static void test_onvif(void)
{
    det_onvif_state_t st;
    det_caps_t c;
    det_set_t s;
    memset(&st, 0, sizeof st);
    memset(&c, 0, sizeof c);
    memset(&s, 0, sizeof s);
    for (int k = 0; k < DET_KINDS; ++k) s.sens[k] = -1, c.sens_step[k] = 1;
    static const char two[] =
        "<trt:Profiles token=\"a\"><tt:VideoSourceConfiguration><tt:SourceToken>S0</tt:SourceToken>"
        "</tt:VideoSourceConfiguration><tt:VideoAnalyticsConfiguration token=\"VAC_0\"/></trt:Profiles>"
        "<trt:Profiles token=\"b\"><tt:VideoSourceConfiguration><tt:SourceToken>S1</tt:SourceToken>"
        "</tt:VideoSourceConfiguration><tt:VideoAnalyticsConfiguration token=\"VAC_1\"/></trt:Profiles>";
    char vac[64];
    CHECK(det_onvif_vac(two, sizeof two - 1, 1, vac, sizeof vac) == 0 && !strcmp(vac, "VAC_1"), "channel 1's: %s", vac);
    CHECK(det_onvif_vac(two, sizeof two - 1, 0, vac, sizeof vac) == 0 && !strcmp(vac, "VAC_0"), "channel 0's: %s", vac);
    CHECK(det_onvif_vac(two, sizeof two - 1, 2, vac, sizeof vac) < 0, "no channel 2: none, never another's");
    CHECK(det_onvif_vac(k_profiles, sizeof k_profiles - 1, 0, st.vac, sizeof st.vac) == 0 && !strcmp(st.vac, "VAC_1"),
          "the profile's analytics configuration (%s)", st.vac);
    det_onvif_supported(k_supported, sizeof k_supported - 1, &c, &st);
    CHECK(c.supported == (CH_EV_MOTION | CH_EV_HUMAN | CH_EV_LINE | CH_EV_INTRUSION), "supported %#x", c.supported);
    CHECK(c.max_lines == 2 && c.max_fields == DET_FIELDS_MAX, "maxInstances 2 lines");
    det_onvif_modules(k_modules, sizeof k_modules - 1, &c, &s, &st);
    CHECK(c.cols == 22 && c.rows == 18 && (c.sensitive & CH_EV_MOTION) && s.sens[0] == 60 &&
              !strcmp(st.module, "MyCellMotionModule") && strstr(st.layout, "CellLayout"),
          "the cell motion engine: 22 x 18, sensitivity 60");
    det_onvif_rules(k_rules, sizeof k_rules - 1, &c, &s, &st);
    CHECK(st.n_rules == 3 && s.grid[0] == 0x3FFFFF && s.grid[1] == 0, "the motion rule's cells");
    CHECK(s.n_lines == 1 && s.lines[0].a.x == 0 && s.lines[0].a.y == 5000 && s.lines[0].b.x == 10000,
          "the line across the middle");
    CHECK(s.n_fields == 1 && s.fields[0].n == 3 && s.fields[0].p[0].x == 2500 && s.fields[0].p[0].y == 2500 &&
              s.fields[0].p[2].y == 7500, "the field, y down");
    CHECK(s.enabled == (CH_EV_MOTION | CH_EV_LINE | CH_EV_INTRUSION), "on: what has rules (%#x)", s.enabled);

    char body[4096];
    CHECK(det_onvif_modify_modules_body(&st, 80, body, sizeof body) > 0 && strstr(body, "Value=\"80\"") &&
              strstr(body, "<tt:CellLayout Columns=\"22\" Rows=\"18\">") && strstr(body, "VAC_1"),
          "ModifyAnalyticsModules keeps the layout");
    /* The line moved, a second one, the field gone, the bottom row of cells. */
    det_set_t w = s;
    w.lines[0].a.y = w.lines[0].b.y = 2500;
    w.n_lines = 2;
    w.lines[1] = (det_line_t){ { 5000, 0 }, { 5000, 10000 }, DET_DIR_BOTH };
    w.n_fields = 0;
    w.grid[0] = 0;
    w.grid[17] = 0x3FFFFF;
    char mod[8192], cre[4096], del[2048];
    CHECK(det_onvif_rules_bodies(&st, &c, &w, mod, sizeof mod, cre, sizeof cre, del, sizeof del) == 0, "bodies fit");
    CHECK(strstr(mod, "Name=\"MinCount\" Value=\"5\"") && strstr(mod, "ActiveCells") &&
              strstr(mod, "<tan:Rule Name=\"Door\"") && strstr(mod, "y=\"0.5000\""),
          "ModifyRules: the motion rule with its items, the line moved: %s", mod);
    CHECK(strstr(cre, "Name=\"vigilLine1\" Type=\"tt:LineDetector\"") && strstr(cre, "x=\"0.0000\" y=\"1.0000\""),
          "CreateRules: the new line: %s", cre);
    CHECK(strstr(del, "<tan:RuleName>Yard</tan:RuleName>"), "DeleteRules: the field: %s", del);
    /* Nothing changed: nothing to create or delete. */
    CHECK(det_onvif_rules_bodies(&st, &c, &s, mod, sizeof mod, cre, sizeof cre, del, sizeof del) == 0 && !cre[0] &&
              !del[0] && mod[0], "the same settings: only ModifyRules");
}

/* ---- checks and JSON ---------------------------------------------------------------------- */

static det_caps_t caps_all(void)
{
    det_caps_t c;
    memset(&c, 0, sizeof c);
    c.supported = c.switchable = CH_EV_DETECTIONS;
    c.sensitive = CH_EV_MOTION | CH_EV_HUMAN;
    for (int k = 0; k < DET_KINDS; ++k) c.sens_step[k] = 1;
    c.sens_step[0] = 20;
    c.cols = 22;
    c.rows = 18;
    c.max_lines = 2;
    c.max_fields = 2;
    c.line_dir = 1;
    c.field_pts = 6;
    return c;
}

static void test_check_json(void)
{
    det_caps_t c = caps_all();
    det_set_t cur, s;
    memset(&cur, 0, sizeof cur);
    for (int k = 0; k < DET_KINDS; ++k) cur.sens[k] = 50;
    s = cur;
    char why[160];
    s.sens[0] = 47;
    s.grid[0] = 0xFFFFFFFF;
    CHECK(det_check(&c, &cur, &s, why, sizeof why) == 1 && s.sens[0] == 40 && s.grid[0] == 0x3FFFFF,
          "snapped to the steps, the grid cut (%s)", why);
    s.n_lines = 3;
    CHECK(det_check(&c, &cur, &s, why, sizeof why) < 0 && strstr(why, "at most 2"), "too many lines: %s", why);
    s.n_lines = 1;
    s.lines[0] = (det_line_t){ { 10, 10 }, { 10, 10 }, 0 };
    CHECK(det_check(&c, &cur, &s, why, sizeof why) < 0, "a line without length");
    s.lines[0].b.x = 20000;
    CHECK(det_check(&c, &cur, &s, why, sizeof why) == 1 && s.lines[0].b.x == DET_COORD, "a point pulled inside");
    s.n_fields = 1;
    s.fields[0].n = 2;
    CHECK(det_check(&c, &cur, &s, why, sizeof why) < 0, "a field of 2 points");
    s.fields[0].n = 7;
    CHECK(det_check(&c, &cur, &s, why, sizeof why) < 0, "a field of 7 points where 6 is the most");

    /* Kinds the camera cannot switch keep their state. */
    det_caps_t c2 = c;
    c2.switchable = CH_EV_MOTION;
    det_set_t a = cur, b = cur;
    a.enabled = CH_EV_HUMAN;
    b.enabled = CH_EV_MOTION | CH_EV_LINE;
    det_check(&c2, &a, &b, why, sizeof why);
    CHECK(b.enabled == (CH_EV_MOTION | CH_EV_HUMAN), "human kept on, line not switched on (%#x)", b.enabled);

    /* JSON both ways. */
    det_set_t j;
    memset(&j, 0, sizeof j);
    for (int k = 0; k < DET_KINDS; ++k) j.sens[k] = -1;
    j.enabled = CH_EV_MOTION | CH_EV_LINE;
    j.sens[0] = 60;
    j.grid[3] = 0x5;
    j.n_lines = 1;
    j.lines[0] = (det_line_t){ { 0, 2500 }, { 10000, 2500 }, DET_DIR_BA };
    j.n_fields = 1;
    j.fields[0] = (det_field_t){ 3, { { 0, 0 }, { 5000, 0 }, { 5000, 5000 } } };
    cJSON *o = det_set_json(&c, &j);
    char *txt = cJSON_PrintUnformatted(o);
    CHECK(txt && strstr(txt, "\"enabled\":[\"motion\",\"line_crossing\"]") && strstr(txt, "\"motion\":60") &&
              strstr(txt, "\"1010000000000000000000\"") && strstr(txt, "\"direction\":\"b_to_a\""),
          "the settings as JSON: %s", txt ? txt : "");
    det_set_t back;
    memset(&back, 0, sizeof back);
    CHECK(det_set_from_json(o, &c, &back, why, sizeof why) == 0 && det_diff(&c, &j, &back, why, sizeof why) == 0,
          "and back (%s)", why);
    free(txt);
    cJSON_Delete(o);
    cJSON *bad = cJSON_Parse("{\"motion_region\": [\"10\"]}");
    CHECK(det_set_from_json(bad, &c, &back, why, sizeof why) < 0, "a region of the wrong shape: %s", why);
    cJSON_Delete(bad);
    bad = cJSON_Parse("{\"lines\": [{\"a\": [0, 0], \"b\": [2, 0]}]}");
    CHECK(det_set_from_json(bad, &c, &back, why, sizeof why) < 0, "a point outside 0..1: %s", why);
    cJSON_Delete(bad);
    bad = cJSON_Parse("{\"enabled\": [\"motion\", \"teleport\"]}");
    CHECK(det_set_from_json(bad, &c, &back, why, sizeof why) < 0, "an unknown kind: %s", why);
    cJSON_Delete(bad);
}

/* ---- the channels -------------------------------------------------------------------------- */

static det_set_t g_cam;                 /* the fake camera's settings */
static int       g_stubborn, g_reads, g_writes, g_slow;

static int f_read(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set,
                  char *err, size_t cap)
{
    (void)quit;
    ++g_reads;
    if (g_slow) sleep_ms(g_slow);
    if (strstr(cam->addr.path, "nodetect")) {
        snprintf(err, cap, "none here");
        return 1;
    }
    if (strstr(cam->addr.path, "down")) {
        snprintf(err, cap, "no answer");
        return -1;
    }
    (void)ch;
    *caps = caps_all();
    *set = g_cam;
    return 0;
}

static int f_write(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err,
                   size_t cap)
{
    (void)cam, (void)ch, (void)quit, (void)err, (void)cap;
    ++g_writes;
    if (!g_stubborn) g_cam = *want;
    return 0;
}

static const det_ops_t k_fake = { f_read, f_write };

static void test_channels(void)
{
    det_set_ops_for_tests(&k_fake);
    det_camera_t cams[3];
    memset(cams, 0, sizeof cams);
    cams[0].addr = cam_url("netip://admin:@10.0.0.1/");
    cams[0].enabled = 1;
    cams[1].addr = cam_url("rtsp://10.0.0.2/nodetect");
    cams[1].enabled = 1;
    cams[2].addr = cam_url("rtsp://10.0.0.3/down");
    cams[2].enabled = 0;
    det_apply(cams, 3);
    memset(&g_cam, 0, sizeof g_cam);
    for (int k = 0; k < DET_KINDS; ++k) g_cam.sens[k] = 40;
    det_info_t i;
    det_poll(0, &i);
    CHECK(i.state == DET_IDLE, "not read yet");
    CHECK(det_read(0, &i) == 0 && i.state == DET_READY && i.backend == DET_BACKEND_NETIP, "read: ready over NETIP");
    CHECK(det_read(1, &i) == 0 && i.state == DET_NONE && i.backend == DET_BACKEND_ONVIF && !strcmp(i.error, "none here"),
          "a camera without: none, why");
    CHECK(det_read(2, &i) == 0 && i.state == DET_OFF, "a disabled camera: off");
    CHECK(det_read(9, &i) == 0 && i.state == DET_OFF, "no camera there");

    det_set_t w = g_cam;
    w.enabled = CH_EV_MOTION;
    w.grid[2] = 0xF0;
    w.sens[0] = 63;
    int wr = det_write(0, &w, &i);
    CHECK(wr == 0 && i.verified == 1 && g_cam.grid[2] == 0xF0 && g_cam.sens[0] == 60, "written and read back (%s)",
          i.mismatch);
    g_stubborn = 1;
    w.grid[2] = 0x0F;
    wr = det_write(0, &w, &i);
    CHECK(wr == 0 && i.verified == 0 && strstr(i.mismatch, "motion grid"), "a camera that keeps its own: %s",
          i.mismatch);
    g_stubborn = 0;
    w.n_lines = 5;
    int writes = g_writes;
    CHECK(det_write(0, &w, &i) < 0 && strstr(i.error, "at most") && g_writes == writes,
          "a bad setting is not sent (%s)", i.error);
    w.n_lines = 0;

    /* The UI's way: queued, busy, then the result. */
    g_slow = 150;
    CHECK(det_request_read(0) == 0, "a read queued");
    det_poll(0, &i);
    CHECK(i.state == DET_BUSY, "busy meanwhile");
    unsigned gen = i.gen;
    for (int t = 0; t < 100 && i.state == DET_BUSY; ++t) {
        sleep_ms(20);
        det_poll(0, &i);
    }
    CHECK(i.state == DET_READY && i.gen != gen, "ready after it");
    w.grid[4] = 0x1;
    CHECK(det_request_write(0, &w) == 0, "a write queued");
    for (int t = 0; t < 100; ++t) {
        sleep_ms(20);
        det_poll(0, &i);
        if (i.state != DET_BUSY) break;
    }
    CHECK(i.state == DET_READY && i.verified == 1 && g_cam.grid[4] == 1, "written by the worker");
    /* A camera changed while asked: its old result is not kept. */
    CHECK(det_request_read(0) == 0, "another read");
    sleep_ms(50);                       /* it runs (150 ms) */
    cams[0].addr = cam_url("netip://admin:@10.0.0.9/");
    det_apply(cams, 3);
    for (int t = 0; t < 100; ++t) {
        sleep_ms(20);
        det_poll(0, &i);
        if (i.state != DET_BUSY) break;
    }
    CHECK(i.state == DET_IDLE, "the replaced camera's read forgotten (%s)", det_state_name(i.state));
    g_slow = 0;
    det_shutdown();
    det_set_ops_for_tests(NULL);
}

/* A SOAP fault's kind: what makes a camera's GetRules "no detection
 * settings" (unsupported) and what stays an error. */
static void test_soap_faults(void)
{
    static const struct { int status; const char *body; disc_rc_t want; } k[] = {
        { 500, "<s:Envelope><s:Body><s:Fault><s:Code><s:Value>s:Sender</s:Value><s:Subcode><s:Value>ter:NotImplemented"
               "</s:Value></s:Subcode></s:Code><s:Reason><s:Text>Method not implemented</s:Text></s:Reason>"
               "</s:Fault></s:Body></s:Envelope>", DISC_EUNSUPPORTED },
        { 500, "<s:Envelope><s:Body><s:Fault><s:Reason><s:Text>The action is not implemented</s:Text></s:Reason>"
               "</s:Fault></s:Body></s:Envelope>", DISC_EUNSUPPORTED },
        { 400, "<s:Envelope><s:Body><s:Fault><s:Code><s:Value>s:Sender</s:Value><s:Subcode><s:Value>ter:ActionNotSupported"
               "</s:Value></s:Subcode></s:Code></s:Fault></s:Body></s:Envelope>", DISC_EUNSUPPORTED },
        { 500, "<s:Envelope><s:Body><s:Fault><s:Code><s:Value>s:Sender</s:Value><s:Subcode><s:Value>ter:InvalidArgVal"
               "</s:Value></s:Subcode></s:Code><s:Reason><s:Text>Rules unavailable</s:Text></s:Reason></s:Fault>"
               "</s:Body></s:Envelope>", DISC_EPROTO },
        { 401, "", DISC_EAUTH },
        { 500, "<html>Internal error</html>", DISC_EUNSUPPORTED },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        disc_http_t r = { .status = k[i].status, .body = (char *)k[i].body, .len = strlen(k[i].body) };
        char err[160];
        disc_rc_t rc = disc_soap_fail(&r, "GetRules", err, sizeof err);
        CHECK(rc == k[i].want, "SOAP fault %u: %s, want %s (%s)", i, disc_rc_name(rc), disc_rc_name(k[i].want), err);
    }
}

int main(void)
{
    test_soap_faults();
    test_cells();
    test_netip();
    test_netip_slots();
    test_onvif();
    test_check_json();
    test_channels();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
