/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect_onvif.c — a camera's detection over ONVIF's Analytics service
 * (detect.h), through disc_ops.h's client (SOAP 1.2, WS-UsernameToken in
 * the camera's clock, HTTP Digest when asked for), with the user and
 * password of the camera's URL.
 *
 * Finding it: the device service as ptz_onvif.c finds it
 * (cameras[].onvif_url, the address discovery heard, port 80, then
 * 8899); GetCapabilities (All): the Analytics and Media XAddrs (GetServices
 * when that has no Analytics: namespace ver20/analytics/wsdl); Media
 * GetProfiles: the first profile's VideoAnalyticsConfiguration token.
 *
 * Reading (Analytics Service Specification 2.x):
 *   GetSupportedRules     RuleDescription Name: tt:CellMotionDetector
 *                         (motion), tt:LineDetector (a line crossed),
 *                         tt:FieldDetector (intrusion), and vendors' rules
 *                         whose names say people, faces or vehicles (shown
 *                         as supported; vigil does not write them);
 *                         maxInstances when it says how many
 *   GetAnalyticsModules   tt:CellMotionEngine: SimpleItem Sensitivity
 *                         (0..100) and ElementItem Layout (tt:CellLayout
 *                         Columns, Rows)
 *   GetRules              CellMotionDetector's ActiveCells (base64 of the
 *                         PackBits-compressed cell bitmap, row by row, the
 *                         first cell in the top bit), LineDetector's
 *                         Segments (tt:Polyline), FieldDetector's Field
 *                         (tt:Polygon)
 * A camera that answers GetRules with a fault (OpenIPC's lists the
 * service and answers "Method not implemented") has none (detect.h).
 *
 * Writing: ModifyAnalyticsModules (Sensitivity, the Layout as read),
 * ModifyRules (ActiveCells with the motion rule's other items as read; a
 * line's or field's points), CreateRules (a new line or field, named
 * vigilLineN / vigilFieldN), DeleteRules (one taken away).
 *
 * Geometry is ONVIF's normalized space: x -1 (left) .. 1, y -1 (bottom)
 * .. 1 (top). A line counts both ways (LineDetector has no standard
 * direction). Which kinds are on is what the camera's rules are: motion
 * while its CellMotionDetector rule is there, a line crossed while a line
 * is drawn; vigil does not create or delete the motion rule.
 *
 * Measured on an XM camera's ONVIF: GetCapabilities only (not
 * GetServices), port 8899, ActiveCells PackBits as above; ModifyRules and
 * CreateRules answer OK and change nothing; ModifyAnalyticsModules'
 * Sensitivity is kept. The read-back after a write shows that (detect.c).
 */
#define _GNU_SOURCE        /* strcasestr */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "detect.h"
#include "disc_ops.h"
#include "disc_proto.h"
#include "discovery.h"
#include "mbedtls/base64.h"
#include "sha1.h"
#include "source.h"

#define CALL_MS   5000
#define NS_AN     "http://www.onvif.org/ver20/analytics/wsdl"
#define NS_MEDIA  "http://www.onvif.org/ver10/media/wsdl"
#define TAN       "xmlns:tan=\"" NS_AN "\""
#define BODY_MAX  16384

/* ---- PackBits and ActiveCells ------------------------------------------------------------ */

size_t det_packbits(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    size_t i = 0, o = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && run < 128 && in[i + run] == in[i]) ++run;
        if (run >= 2) {
            if (o + 2 > cap) return 0;
            out[o++] = (uint8_t)(257 - run);   /* -(run - 1) */
            out[o++] = in[i];
            i += run;
            continue;
        }
        /* Literals up to the next run of 2 or more (or 128). */
        size_t lit = 1;
        while (i + lit < n && lit < 128 && !(i + lit + 1 < n && in[i + lit] == in[i + lit + 1])) ++lit;
        if (o + 1 + lit > cap) return 0;
        out[o++] = (uint8_t)(lit - 1);
        memcpy(out + o, in + i, lit);
        o += lit;
        i += lit;
    }
    return o;
}

long det_unpackbits(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    size_t i = 0, o = 0;
    while (i < n) {
        int8_t h = (int8_t)in[i++];
        if (h >= 0) {
            size_t lit = (size_t)h + 1;
            if (i + lit > n) return -1;
            if (o + lit > cap) lit = o < cap ? cap - o : 0;
            memcpy(out + o, in + i, lit);
            o += lit;
            i += (size_t)h + 1;
        } else if (h != -128) {
            size_t run = (size_t)(1 - h);
            if (i >= n) return -1;
            for (size_t k = 0; k < run && o < cap; ++k) out[o++] = in[i];
            ++i;
        }
    }
    return (long)o;
}

int det_cells_decode(const char *b64, int cols, int rows, uint32_t *grid)
{
    uint8_t packed[1024], bits[(DET_GRID_MAX * DET_GRID_MAX + 7) / 8];
    size_t pn = 0;
    if (cols <= 0 || rows <= 0 || cols > 32 || rows > DET_GRID_MAX) return -1;
    if (mbedtls_base64_decode(packed, sizeof packed, &pn, (const unsigned char *)b64, strlen(b64)) != 0) return -1;
    memset(bits, 0, sizeof bits);
    if (det_unpackbits(packed, pn, bits, sizeof bits) < 0) return -1;
    for (int r = 0; r < rows; ++r) {
        grid[r] = 0;
        for (int c = 0; c < cols; ++c) {
            int k = r * cols + c;
            if (bits[k / 8] & (0x80 >> (k % 8))) grid[r] |= 1u << c;
        }
    }
    return 0;
}

int det_cells_encode(const uint32_t *grid, int cols, int rows, char *out, size_t cap)
{
    uint8_t bits[(DET_GRID_MAX * DET_GRID_MAX + 7) / 8], packed[sizeof bits * 2 + 8];
    if (cols <= 0 || rows <= 0 || cols > 32 || rows > DET_GRID_MAX) return -1;
    memset(bits, 0, sizeof bits);
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c)
            if (grid[r] >> c & 1) {
                int k = r * cols + c;
                bits[k / 8] |= (uint8_t)(0x80 >> (k % 8));
            }
    size_t nb = ((size_t)(cols * rows) + 7) / 8;
    size_t pn = det_packbits(bits, nb, packed, sizeof packed);
    return pn ? base64_encode(packed, pn, out, cap) : -1;
}

/* ---- the wire ------------------------------------------------------------------------------ */

static void esc(const char *s, char *out, size_t cap)
{
    size_t o = 0;
    for (; *s && o + 7 < cap; ++s) {
        const char *e = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : *s == '"' ? "&quot;" : NULL;
        if (e) {
            size_t n = strlen(e);
            memcpy(out + o, e, n);
            o += n;
        } else {
            out[o++] = *s;
        }
    }
    out[o] = 0;
}

/* Does a rule's type name say `what` (any case)? */
static int says(const char *type, const char *what) { return strcasestr(type, what) != NULL; }

/* The kind a rule type is (the CH_EV_* bit index), -1 for one vigil does not know. */
static int kind_of(const char *type)
{
    const char *t = strchr(type, ':') ? strchr(type, ':') + 1 : type;
    if (!strcmp(t, "CellMotionDetector") || !strcmp(t, "MotionRegionDetector")) return 0;
    if (!strcmp(t, "LineDetector")) return 4;
    if (!strcmp(t, "FieldDetector")) return 5;
    if (says(t, "Face")) return 2;
    if (says(t, "Human") || says(t, "People") || says(t, "Person")) return 1;
    if (says(t, "Vehicle") || says(t, "Car") || says(t, "LicensePlate")) return 3;
    if (says(t, "Tripwire") || says(t, "LineCross")) return 4;
    if (says(t, "Intrusion") || says(t, "Field")) return 5;
    return -1;
}

static int is_std(const char *type, const char *local)
{
    const char *t = strchr(type, ':') ? strchr(type, ':') + 1 : type;
    return !strcmp(t, local);
}

int det_onvif_vac(const char *xml, size_t len, int channel, char *out, size_t cap)
{
    size_t tag, c0, c1, after, from = 0;
    char mine[2][64];
    const int only = disc_onvif_channel_profiles(xml, len, channel, mine, NULL) > 0;
    out[0] = 0;
    if (!only && channel > 0) return -1;            /* no such channel: never another's */
    /* the first of device channel `channel`'s profiles that has one (any
     * profile's where the answer has no such channel) */
    while (disc_xml_elem(xml, len, "Profiles", from, &tag, &c0, &c1, &after) == 0) {
        char tok[64] = "";
        size_t at = tag, vt;
        disc_xml_attr(xml, len, "Profiles", "token", tok, sizeof tok, &at);
        from = after;
        if (only && strcmp(tok, mine[0]) && strcmp(tok, mine[1])) continue;
        if (disc_xml_elem(xml + c0, c1 - c0, "VideoAnalyticsConfiguration", 0, &vt, NULL, NULL, NULL) < 0) continue;
        size_t va = vt;
        if (disc_xml_attr(xml + c0, c1 - c0, "VideoAnalyticsConfiguration", "token", out, cap, &va) == 0 && out[0])
            return 0;
    }
    return -1;
}

void det_onvif_supported(const char *xml, size_t len, det_caps_t *caps, det_onvif_state_t *st)
{
    (void)st;
    size_t tag, after, from = 0;
    while (disc_xml_elem(xml, len, "RuleDescription", from, &tag, NULL, NULL, &after) == 0) {
        char name[64] = "", maxi[16] = "";
        size_t at = tag;
        disc_xml_attr(xml, len, "RuleDescription", "Name", name, sizeof name, &at);
        at = tag;
        disc_xml_attr(xml, len, "RuleDescription", "maxInstances", maxi, sizeof maxi, &at);
        int k = kind_of(name), mx = atoi(maxi);
        if (k >= 0) caps->supported |= 1u << k;
        if (is_std(name, "LineDetector")) {
            caps->max_lines = mx > 0 && mx < DET_LINES_MAX ? mx : DET_LINES_MAX;
        } else if (is_std(name, "FieldDetector")) {
            caps->max_fields = mx > 0 && mx < DET_FIELDS_MAX ? mx : DET_FIELDS_MAX;
            caps->field_pts = DET_PTS_MAX;
        }
        from = after;
    }
}

/* A SimpleItem's value inside xml[0..len). */
static int simple(const char *xml, size_t len, const char *name, char *out, size_t cap)
{
    size_t tag, after, from = 0;
    while (disc_xml_elem(xml, len, "SimpleItem", from, &tag, NULL, NULL, &after) == 0) {
        char n[64];
        size_t at = tag;
        if (disc_xml_attr(xml, len, "SimpleItem", "Name", n, sizeof n, &at) == 0 && !strcmp(n, name)) {
            at = tag;
            return disc_xml_attr(xml, len, "SimpleItem", "Value", out, cap, &at);
        }
        from = after;
    }
    return -1;
}

/* An ElementItem's content: 0 with [*c0, *c1). */
static int element(const char *xml, size_t len, const char *name, size_t *c0, size_t *c1)
{
    size_t tag, after, from = 0;
    while (disc_xml_elem(xml, len, "ElementItem", from, &tag, c0, c1, &after) == 0) {
        char n[64];
        size_t at = tag;
        if (disc_xml_attr(xml, len, "ElementItem", "Name", n, sizeof n, &at) == 0 && !strcmp(n, name)) return 0;
        from = after;
    }
    return -1;
}

static int from_onvif_x(double x) { return (int)((x + 1) / 2 * DET_COORD + 0.5); }
static int from_onvif_y(double y) { return (int)((1 - y) / 2 * DET_COORD + 0.5); }
static double to_onvif_x(int x) { return (double)x * 2 / DET_COORD - 1; }
static double to_onvif_y(int y) { return 1 - (double)y * 2 / DET_COORD; }

/* The Points in xml[0..len), at most `max`. */
static int points(const char *xml, size_t len, det_pt_t *p, int max)
{
    size_t tag, after, from = 0;
    int n = 0;
    while (n < max && disc_xml_elem(xml, len, "Point", from, &tag, NULL, NULL, &after) == 0) {
        char x[32], y[32];
        size_t at = tag;
        int okx = disc_xml_attr(xml, len, "Point", "x", x, sizeof x, &at) == 0;
        at = tag;
        int oky = disc_xml_attr(xml, len, "Point", "y", y, sizeof y, &at) == 0;
        if (okx && oky) {
            double fx = strtod(x, NULL), fy = strtod(y, NULL);
            if (fx < -1) fx = -1;
            if (fx > 1) fx = 1;
            if (fy < -1) fy = -1;
            if (fy > 1) fy = 1;
            p[n].x = from_onvif_x(fx);
            p[n].y = from_onvif_y(fy);
            ++n;
        }
        from = after;
    }
    return n;
}

void det_onvif_modules(const char *xml, size_t len, det_caps_t *caps, det_set_t *s, det_onvif_state_t *st)
{
    size_t tag, c0, c1, after, from = 0;
    while (disc_xml_elem(xml, len, "AnalyticsModule", from, &tag, &c0, &c1, &after) == 0) {
        char name[64] = "", type[64] = "";
        size_t at = tag;
        disc_xml_attr(xml, len, "AnalyticsModule", "Name", name, sizeof name, &at);
        at = tag;
        disc_xml_attr(xml, len, "AnalyticsModule", "Type", type, sizeof type, &at);
        if (is_std(type, "CellMotionEngine") && !st->module[0]) {
            snprintf(st->module, sizeof st->module, "%s", name);
            caps->supported |= CH_EV_MOTION;
            char v[16];
            if (simple(xml + c0, c1 - c0, "Sensitivity", v, sizeof v) == 0) {
                caps->sensitive |= CH_EV_MOTION;
                caps->sens_step[0] = 1;
                int sv = atoi(v);
                s->sens[0] = sv < 0 ? 0 : sv > 100 ? 100 : sv;
            }
            size_t l0, l1;
            if (element(xml + c0, c1 - c0, "Layout", &l0, &l1) == 0 && l1 - l0 < sizeof st->layout) {
                memcpy(st->layout, xml + c0 + l0, l1 - l0);
                st->layout[l1 - l0] = 0;
                char cs[8] = "", rs[8] = "";
                size_t t2;
                if (disc_xml_elem(st->layout, strlen(st->layout), "CellLayout", 0, &t2, NULL, NULL, NULL) == 0) {
                    size_t a2 = t2;
                    disc_xml_attr(st->layout, strlen(st->layout), "CellLayout", "Columns", cs, sizeof cs, &a2);
                    a2 = t2;
                    disc_xml_attr(st->layout, strlen(st->layout), "CellLayout", "Rows", rs, sizeof rs, &a2);
                }
                int cols = atoi(cs), rows = atoi(rs);
                if (cols > 0 && cols <= 32 && rows > 0 && rows <= DET_GRID_MAX) {
                    caps->cols = cols;
                    caps->rows = rows;
                }
            }
        }
        from = after;
    }
}

void det_onvif_rules(const char *xml, size_t len, det_caps_t *caps, det_set_t *s, det_onvif_state_t *st)
{
    size_t tag, c0, c1, after, from = 0;
    while (st->n_rules < DET_ONVIF_RULES && disc_xml_elem(xml, len, "Rule", from, &tag, &c0, &c1, &after) == 0) {
        det_onvif_rule_t *r = &st->rules[st->n_rules];
        memset(r, 0, sizeof *r);
        r->index = -1;
        size_t at = tag;
        disc_xml_attr(xml, len, "Rule", "Name", r->name, sizeof r->name, &at);
        at = tag;
        disc_xml_attr(xml, len, "Rule", "Type", r->type, sizeof r->type, &at);
        from = after;
        if (!r->name[0]) continue;
        r->kind = kind_of(r->type);
        const char *p = xml + c0;
        size_t pl = c1 - c0, e0, e1;
        if (r->kind >= 0) {
            caps->supported |= 1u << r->kind;
            s->enabled |= 1u << r->kind;
        }
        if (is_std(r->type, "CellMotionDetector")) {
            /* Its other items (MinCount, the delays), written back as they are. */
            size_t t2, a2, f2 = 0;
            int k = 0;
            while (k < 7 && disc_xml_elem(p, pl, "SimpleItem", f2, &t2, NULL, NULL, &a2) == 0) {
                size_t q = t2;
                char nn[64], vv[96];
                if (disc_xml_attr(p, pl, "SimpleItem", "Name", nn, sizeof nn, &q) == 0 && strcmp(nn, "ActiveCells")) {
                    q = t2;
                    disc_xml_attr(p, pl, "SimpleItem", "Value", vv, sizeof vv, &q);
                    snprintf(st->motion_items[k][0], sizeof st->motion_items[k][0], "%s", nn);
                    snprintf(st->motion_items[k][1], sizeof st->motion_items[k][1], "%s", vv);
                    ++k;
                }
                f2 = a2;
            }
            char cells[512];
            if (caps->cols > 0 && simple(p, pl, "ActiveCells", cells, sizeof cells) == 0 &&
                det_cells_decode(cells, caps->cols, caps->rows, s->grid) == 0)
                r->index = 0;
            else
                caps->cols = caps->rows = 0;       /* cells vigil cannot read: not set here */
        } else if (is_std(r->type, "LineDetector") && s->n_lines < DET_LINES_MAX &&
                   element(p, pl, "Segments", &e0, &e1) == 0) {
            det_pt_t pts[2];
            if (points(p + e0, e1 - e0, pts, 2) == 2) {
                r->index = s->n_lines;
                s->lines[s->n_lines++] = (det_line_t){ pts[0], pts[1], DET_DIR_BOTH };
                if (!caps->max_lines) caps->max_lines = DET_LINES_MAX;
            }
        } else if (is_std(r->type, "FieldDetector") && s->n_fields < DET_FIELDS_MAX &&
                   element(p, pl, "Field", &e0, &e1) == 0) {
            det_field_t *f = &s->fields[s->n_fields];
            f->n = points(p + e0, e1 - e0, f->p, DET_PTS_MAX);
            if (f->n >= 3) {
                r->index = s->n_fields++;
                if (!caps->max_fields) caps->max_fields = DET_FIELDS_MAX;
                caps->field_pts = DET_PTS_MAX;
            }
        }
        ++st->n_rules;
    }
}

int det_onvif_modify_modules_body(const det_onvif_state_t *st, int sens, char *out, size_t cap)
{
    char tok[96], name[96];
    esc(st->vac, tok, sizeof tok);
    esc(st->module, name, sizeof name);
    int n = snprintf(out, cap,
                     "<tan:ModifyAnalyticsModules " TAN "><tan:ConfigurationToken>%s</tan:ConfigurationToken>"
                     "<tan:AnalyticsModule Name=\"%s\" Type=\"tt:CellMotionEngine\"><tt:Parameters>"
                     "<tt:SimpleItem Name=\"Sensitivity\" Value=\"%d\"/>%s%s%s</tt:Parameters></tan:AnalyticsModule>"
                     "</tan:ModifyAnalyticsModules>",
                     tok, name, sens, st->layout[0] ? "<tt:ElementItem Name=\"Layout\">" : "", st->layout,
                     st->layout[0] ? "</tt:ElementItem>" : "");
    return n > 0 && (size_t)n < cap ? n : -1;
}

/* Append to out[*o..cap). */
static int put(char *out, size_t cap, size_t *o, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int put(char *out, size_t cap, size_t *o, const char *fmt, ...)
{
    if (*o >= cap) return -1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *o, cap - *o, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *o) {
        *o = cap;
        return -1;
    }
    *o += (size_t)n;
    return 0;
}

static void pts_xml(char *out, size_t cap, size_t *o, const det_pt_t *p, int n)
{
    for (int k = 0; k < n; ++k)
        put(out, cap, o, "<tt:Point x=\"%.4f\" y=\"%.4f\"/>", to_onvif_x(p[k].x), to_onvif_y(p[k].y));
}

/* A rule: line `l`, field `f` or the motion rule (cells). */
static void rule_xml(char *out, size_t cap, size_t *o, const char *name, const char *type, const det_line_t *l,
                     const det_field_t *f, const char *motion_items)
{
    char n[96], t[96];
    esc(name, n, sizeof n);
    esc(type, t, sizeof t);
    put(out, cap, o, "<tan:Rule Name=\"%s\" Type=\"%s\"><tt:Parameters>", n, t);
    if (l) {
        put(out, cap, o, "<tt:ElementItem Name=\"Segments\"><tt:Polyline>");
        det_pt_t p[2] = { l->a, l->b };
        pts_xml(out, cap, o, p, 2);
        put(out, cap, o, "</tt:Polyline></tt:ElementItem>");
    } else if (f) {
        put(out, cap, o, "<tt:ElementItem Name=\"Field\"><tt:Polygon>");
        pts_xml(out, cap, o, f->p, f->n);
        put(out, cap, o, "</tt:Polygon></tt:ElementItem>");
    } else if (motion_items) {
        put(out, cap, o, "%s", motion_items);
    }
    put(out, cap, o, "</tt:Parameters></tan:Rule>");
}

/* A name no rule has: vigilLine1, vigilLine2, ... */
static void new_name(const det_onvif_state_t *st, const char *base, int *next, char *out, size_t cap)
{
    for (;;) {
        snprintf(out, cap, "%s%d", base, (*next)++);
        int taken = 0;
        for (int i = 0; i < st->n_rules && !taken; ++i) taken = !strcmp(st->rules[i].name, out);
        if (!taken) return;
    }
}

int det_onvif_rules_bodies(const det_onvif_state_t *st, const det_caps_t *caps, const det_set_t *s, char *modify,
                           size_t mcap, char *create, size_t ccap, char *del, size_t dcap)
{
    char tok[96];
    esc(st->vac, tok, sizeof tok);
    size_t mo = 0, co = 0, dl = 0;
    int nm = 0, nc = 0, nd = 0;
    put(modify, mcap, &mo, "<tan:ModifyRules " TAN "><tan:ConfigurationToken>%s</tan:ConfigurationToken>", tok);
    put(create, ccap, &co, "<tan:CreateRules " TAN "><tan:ConfigurationToken>%s</tan:ConfigurationToken>", tok);
    put(del, dcap, &dl, "<tan:DeleteRules " TAN "><tan:ConfigurationToken>%s</tan:ConfigurationToken>", tok);
    int line_used[DET_LINES_MAX] = { 0 }, field_used[DET_FIELDS_MAX] = { 0 };
    for (int i = 0; i < st->n_rules; ++i) {
        const det_onvif_rule_t *r = &st->rules[i];
        if (is_std(r->type, "CellMotionDetector") && r->index == 0 && caps->cols > 0) {
            char cells[512], items[1024];
            if (det_cells_encode(s->grid, caps->cols, caps->rows, cells, sizeof cells) < 0) return -1;
            size_t io = 0;
            /* The rule's other items as the camera has them. */
            for (int k = 0; k < (int)(sizeof st->motion_items / sizeof st->motion_items[0]) &&
                            st->motion_items[k][0][0]; ++k) {
                char nn[96], vv[160];
                esc(st->motion_items[k][0], nn, sizeof nn);
                esc(st->motion_items[k][1], vv, sizeof vv);
                put(items, sizeof items, &io, "<tt:SimpleItem Name=\"%s\" Value=\"%s\"/>", nn, vv);
            }
            put(items, sizeof items, &io, "<tt:SimpleItem Name=\"ActiveCells\" Value=\"%s\"/>", cells);
            rule_xml(modify, mcap, &mo, r->name, r->type, NULL, NULL, items);
            ++nm;
        } else if (is_std(r->type, "LineDetector") && r->index >= 0 && caps->max_lines > 0) {
            if (r->index < s->n_lines) {
                rule_xml(modify, mcap, &mo, r->name, r->type, &s->lines[r->index], NULL, NULL);
                line_used[r->index] = 1;
                ++nm;
            } else {
                char n[96];
                esc(r->name, n, sizeof n);
                put(del, dcap, &dl, "<tan:RuleName>%s</tan:RuleName>", n);
                ++nd;
            }
        } else if (is_std(r->type, "FieldDetector") && r->index >= 0 && caps->max_fields > 0) {
            if (r->index < s->n_fields) {
                rule_xml(modify, mcap, &mo, r->name, r->type, NULL, &s->fields[r->index], NULL);
                field_used[r->index] = 1;
                ++nm;
            } else {
                char n[96];
                esc(r->name, n, sizeof n);
                put(del, dcap, &dl, "<tan:RuleName>%s</tan:RuleName>", n);
                ++nd;
            }
        }
    }
    int next_l = 1, next_f = 1;
    for (int i = 0; caps->max_lines > 0 && i < s->n_lines; ++i) {
        if (line_used[i]) continue;
        char n[64];
        new_name(st, "vigilLine", &next_l, n, sizeof n);
        rule_xml(create, ccap, &co, n, "tt:LineDetector", &s->lines[i], NULL, NULL);
        ++nc;
    }
    for (int i = 0; caps->max_fields > 0 && i < s->n_fields; ++i) {
        if (field_used[i]) continue;
        char n[64];
        new_name(st, "vigilField", &next_f, n, sizeof n);
        rule_xml(create, ccap, &co, n, "tt:FieldDetector", NULL, &s->fields[i], NULL);
        ++nc;
    }
    put(modify, mcap, &mo, "</tan:ModifyRules>");
    put(create, ccap, &co, "</tan:CreateRules>");
    put(del, dcap, &dl, "</tan:DeleteRules>");
    if (mo >= mcap || co >= ccap || dl >= dcap) return -1;
    if (!nm) modify[0] = 0;
    if (!nc) create[0] = 0;
    if (!nd) del[0] = 0;
    return 0;
}

/* ---- the calls ------------------------------------------------------------------------------ */

typedef struct {
    char host[128], user[CAM_USER_MAX], pass[CAM_PASS_MAX], onvif_url[160];
    const volatile int *quit;
    disc_onvif_t dev, an, media;
    disc_rc_t last;                 /* the last call's result */
    int  channel;                   /* the device's channel, its profiles' */
} conn_t;

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

static int call(conn_t *c, disc_onvif_t *svc, const char *body, const char *what, disc_http_t *r, char *err, size_t cap)
{
    disc_http_t tmp;
    disc_http_t *rr = r ? r : &tmp;
    disc_rc_t rc = disc_onvif_call(svc, NULL, NULL, body, CALL_MS, rr, what, err, cap);
    c->last = rc;
    if (rc != DISC_OK) return rc == DISC_EUNSUPPORTED ? 1 : -1;
    if (!r) free(tmp.body);
    return 0;
}

static int service_addr(const char *xml, size_t len, const char *cap_el, const char *ns, char *out, size_t cap)
{
    size_t c0, c1, after, from = 0;
    out[0] = 0;
    if (disc_xml_elem(xml, len, cap_el, 0, NULL, &c0, &c1, NULL) == 0 &&
        disc_xml_text(xml + c0, c1 - c0, "XAddr", out, cap, NULL) == 0 && !strncasecmp(out, "http://", 7))
        return 0;
    while (disc_xml_elem(xml, len, "Service", from, NULL, &c0, &c1, &after) == 0) {
        char n[96];
        if (disc_xml_text(xml + c0, c1 - c0, "Namespace", n, sizeof n, NULL) == 0 && !strcmp(n, ns) &&
            disc_xml_text(xml + c0, c1 - c0, "XAddr", out, cap, NULL) == 0 && !strncasecmp(out, "http://", 7))
            return 0;
        from = after;
    }
    out[0] = 0;
    return -1;
}

static int sub(conn_t *c, disc_onvif_t *svc, const char *xaddr)
{
    if (disc_onvif_init(svc, xaddr, c->onvif_url[0] ? NULL : c->host, c->user, c->pass) < 0) return -1;
    svc->clock_offset = c->dev.clock_offset;
    svc->stop = c->quit;
    return 0;
}

/* The device service, then the Analytics and Media ones. 0, 1 none, -1. */
static int find(conn_t *c, char *err, size_t cap)
{
    char cand[3][192];
    int n = 0;
    if (c->onvif_url[0]) {
        snprintf(cand[n++], sizeof cand[0], "%s", c->onvif_url);
    } else {
        char x[160];
        if (disc_xaddr_of(c->host, x, sizeof x) == 0 && !strncasecmp(x, "http://", 7))
            snprintf(cand[n++], sizeof cand[0], "%s", x);
        snprintf(cand[n++], sizeof cand[0], "http://%s/onvif/device_service", c->host);
        snprintf(cand[n++], sizeof cand[0], "http://%s:8899/onvif/device_service", c->host);
    }
    snprintf(err, cap, "no ONVIF device service");
    for (int i = 0; i < n && !(c->quit && *c->quit); ++i) {
        if (disc_onvif_init(&c->dev, cand[i], c->onvif_url[0] ? NULL : c->host, c->user, c->pass) < 0) continue;
        c->dev.stop = c->quit;
        disc_onvif_clock(&c->dev);
        disc_http_t r;
        char e[128];
        char an[192] = "", media[192] = "";
        int rc = call(c, &c->dev, "<tds:GetCapabilities><tds:Category>All</tds:Category></tds:GetCapabilities>",
                      "GetCapabilities", &r, e, sizeof e);
        if (rc == 0) {
            service_addr(r.body, r.len, "Analytics", NS_AN, an, sizeof an);
            service_addr(r.body, r.len, "Media", NS_MEDIA, media, sizeof media);
            free(r.body);
        }
        if (rc != -1 && (!an[0] || !media[0])) {
            if (call(c, &c->dev, "<tds:GetServices><tds:IncludeCapability>false</tds:IncludeCapability>"
                                 "</tds:GetServices>", "GetServices", &r, e, sizeof e) == 0) {
                if (!an[0]) service_addr(r.body, r.len, "-", NS_AN, an, sizeof an);
                if (!media[0]) service_addr(r.body, r.len, "-", NS_MEDIA, media, sizeof media);
                free(r.body);
                rc = 0;
            }
        }
        if (rc != 0) {
            snprintf(err, cap, "%.70s: %s", cand[i], e);
            if (strstr(e, "not authorized")) return -1;
            continue;
        }
        if (!an[0] || !media[0]) {
            snprintf(err, cap, "the camera has no ONVIF analytics service");
            return 1;
        }
        if (sub(c, &c->an, an) < 0 || sub(c, &c->media, media) < 0) continue;
        return 0;
    }
    return -1;
}

static int conn_init(conn_t *c, const det_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    memset(c, 0, sizeof *c);
    if (cam_addr_login(&cam->addr, "admin", c->host, sizeof c->host, c->user, sizeof c->user, c->pass,
                       sizeof c->pass) < 0) {
        snprintf(err, cap, "no camera address ONVIF can use");
        return -1;
    }
    cam_addr_onvif_url(&cam->addr, c->onvif_url, sizeof c->onvif_url);
    c->channel = cam->addr.channel;
    c->quit = quit;
    return 0;
}

/* Everything read: 0, 1 none, -1. */
static int read_all(conn_t *c, det_caps_t *caps, det_set_t *s, det_onvif_state_t *st, char *err, size_t cap)
{
    memset(caps, 0, sizeof *caps);
    memset(s, 0, sizeof *s);
    memset(st, 0, sizeof *st);
    for (int k = 0; k < DET_KINDS; ++k) {
        s->sens[k] = -1;
        caps->sens_step[k] = 1;
    }
    int rc = find(c, err, cap);
    if (rc) return rc;
    disc_http_t r;
    if ((rc = call(c, &c->media, "<trt:GetProfiles/>", "GetProfiles", &r, err, cap)) != 0) return rc;
    int ok = det_onvif_vac(r.body, r.len, c->channel, st->vac, sizeof st->vac) == 0;
    free(r.body);
    if (!ok) {
        snprintf(err, cap, "no video analytics configuration in the camera's media profile");
        return 1;
    }
    char body[512], tok[96];
    esc(st->vac, tok, sizeof tok);
    snprintf(body, sizeof body,
             "<tan:GetSupportedRules " TAN "><tan:ConfigurationToken>%s</tan:ConfigurationToken></tan:GetSupportedRules>",
             tok);
    if (call(c, &c->an, body, "GetSupportedRules", &r, err, cap) == 0) {
        det_onvif_supported(r.body, r.len, caps, st);
        free(r.body);
    }
    snprintf(body, sizeof body,
             "<tan:GetAnalyticsModules " TAN "><tan:ConfigurationToken>%s</tan:ConfigurationToken>"
             "</tan:GetAnalyticsModules>", tok);
    if (call(c, &c->an, body, "GetAnalyticsModules", &r, err, cap) == 0) {
        det_onvif_modules(r.body, r.len, caps, s, st);
        free(r.body);
    }
    snprintf(body, sizeof body,
             "<tan:GetRules " TAN "><tan:ConfigurationToken>%s</tan:ConfigurationToken></tan:GetRules>", tok);
    if ((rc = call(c, &c->an, body, "GetRules", &r, err, cap)) != 0) {
        /* A camera that lists the service but answers its rules with a
         * fault saying it has no such method (OpenIPC's: ter:NotImplemented,
         * "Method not implemented") has no detection settings to show:
         * none, not an error. Any other failure is one. */
        if (rc < 0 && c->last != DISC_EUNSUPPORTED) return rc;
        char why[96];
        snprintf(why, sizeof why, "%s", err);
        snprintf(err, cap, "the camera's ONVIF has no detection settings (%s)", why);
        return 1;
    }
    det_onvif_rules(r.body, r.len, caps, s, st);
    free(r.body);
    if (caps->cols > 0 && st->module[0] == 0) caps->cols = caps->rows = 0;
    /* What is set here: cells and sensitivity through the engine and its
     * rule, lines and fields through their rules. Turning a kind on or
     * off is drawing or removing its rules: nothing is switchable. */
    if (!caps->supported) {
        snprintf(err, cap, "the camera's analytics have no rule vigil knows");
        return 1;
    }
    err[0] = 0;
    return 0;
}

static int oread(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set,
                 char *err, size_t cap)
{
    (void)ch;
    conn_t c;
    if (conn_init(&c, cam, quit, err, cap) < 0) return -1;
    det_onvif_state_t *st = calloc(1, sizeof *st);
    int rc = st ? read_all(&c, caps, set, st, err, cap) : -1;
    free(st);
    wipe(&c, sizeof c);
    return rc;
}

static int owrite(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err,
                  size_t cap)
{
    (void)ch;
    conn_t c;
    if (conn_init(&c, cam, quit, err, cap) < 0) return -1;
    det_onvif_state_t *st = calloc(1, sizeof *st);
    char *mod = malloc(BODY_MAX), *cre = malloc(BODY_MAX), *del = malloc(BODY_MAX);
    det_caps_t caps;
    det_set_t cur;
    int rc = st && mod && cre && del ? read_all(&c, &caps, &cur, st, err, cap) : -1;
    if (rc == 0 && (caps.sensitive & CH_EV_MOTION) && st->module[0] && want->sens[0] >= 0 &&
        want->sens[0] != cur.sens[0]) {
        if (det_onvif_modify_modules_body(st, want->sens[0], mod, BODY_MAX) < 0) rc = -1;
        else rc = call(&c, &c.an, mod, "ModifyAnalyticsModules", NULL, err, cap) ? -1 : 0;
    }
    if (rc == 0 && det_onvif_rules_bodies(st, &caps, want, mod, BODY_MAX, cre, BODY_MAX, del, BODY_MAX) < 0) {
        snprintf(err, cap, "the rules do not fit a request");
        rc = -1;
    }
    if (rc == 0 && del[0] && call(&c, &c.an, del, "DeleteRules", NULL, err, cap)) rc = -1;
    if (rc == 0 && mod[0] && call(&c, &c.an, mod, "ModifyRules", NULL, err, cap)) rc = -1;
    if (rc == 0 && cre[0] && call(&c, &c.an, cre, "CreateRules", NULL, err, cap)) rc = -1;
    free(st);
    free(mod);
    free(cre);
    free(del);
    wipe(&c, sizeof c);
    return rc;
}

const det_ops_t det_onvif_ops = { oread, owrite };
