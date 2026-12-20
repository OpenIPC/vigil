/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plate_onvif.c — licence plates in ONVIF analytics metadata (plate_onvif.h). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "disc_proto.h"
#include "plate_onvif.h"
#include "rec_fmt.h"

/* &#NNN; and &#xHHH; into UTF-8, in place (the scanner leaves them). */
static void numeric_refs(char *s)
{
    char *o = s;
    for (char *p = s; *p;) {
        if (p[0] == '&' && p[1] == '#') {
            char *end;
            int hex = p[2] == 'x' || p[2] == 'X';
            unsigned long v = strtoul(p + 2 + hex, &end, hex ? 16 : 10);
            if (end > p + 2 + hex && *end == ';' && v > 0 && v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF)) {
                if (v < 0x80) {
                    *o++ = (char)v;
                } else if (v < 0x800) {
                    *o++ = (char)(0xC0 | v >> 6);
                    *o++ = (char)(0x80 | (v & 0x3F));
                } else if (v < 0x10000) {
                    *o++ = (char)(0xE0 | v >> 12);
                    *o++ = (char)(0x80 | (v >> 6 & 0x3F));
                    *o++ = (char)(0x80 | (v & 0x3F));
                } else {
                    *o++ = (char)(0xF0 | v >> 18);
                    *o++ = (char)(0x80 | (v >> 12 & 0x3F));
                    *o++ = (char)(0x80 | (v >> 6 & 0x3F));
                    *o++ = (char)(0x80 | (v & 0x3F));
                }
                p = end + 1;
                continue;
            }
        }
        *o++ = *p++;
    }
    *o = 0;
}

/* A StringLikelihood child `local` of x[0, len): its text (cleaned). */
static void text_of(const char *x, size_t len, const char *local, char *out, size_t cap)
{
    char raw[160];
    out[0] = 0;
    if (disc_xml_text(x, len, local, raw, sizeof raw, NULL) < 0) return;
    numeric_refs(raw);
    plate_clean(raw, strlen(raw), out, cap);
}

/* Likelihood as a share: 0..1 (the schema's float), some cameras' 0..100. */
static int conf_of(const char *x, size_t len)
{
    char v[24];
    if (disc_xml_attr(x, len, "PlateNumber", "Likelihood", v, sizeof v, NULL) < 0 || !v[0]) return -1;
    char *end;
    double d = strtod(v, &end);
    if (end == v || !(d >= 0)) return -1;
    if (d <= 1.0) d *= 100;
    return d > 100 ? 100 : (int)(d + 0.5);
}

/* One LicensePlateInfo's content x[0, len). 0 with `p`, or -1 (no number). */
static int plate_info(const char *x, size_t len, const char *object, plate_t *p)
{
    memset(p, 0, sizeof *p);
    text_of(x, len, "PlateNumber", p->text, sizeof p->text);
    if (!p->text[0]) return -1;
    p->conf = conf_of(x, len);
    text_of(x, len, "PlateType", p->kind, sizeof p->kind);
    text_of(x, len, "CountryCode", p->country, sizeof p->country);
    snprintf(p->object, sizeof p->object, "%s", object ? object : "");
    p->src = PLATE_SRC_ONVIF;
    return 0;
}

static int seen(const plate_t *out, int n, const plate_t *p)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(out[i].text, p->text) && !strcmp(out[i].object, p->object)) return 1;
    return 0;
}

int plate_onvif_parse(const char *xml, size_t len, plate_t *out, int max)
{
    if (!xml || !len || max <= 0 || !memmem(xml, len, "PlateNumber", 11)) return 0;
    int n = 0;
    size_t from = 0, tag, c0, c1, after;
    /* The scene's objects: each one's plate, with its id. */
    while (n < max && disc_xml_elem(xml, len, "Object", from, &tag, &c0, &c1, &after) == 0) {
        char id[PLATE_OBJECT] = "";
        disc_xml_attr(xml + tag, after - tag, "Object", "ObjectId", id, sizeof id, NULL);
        size_t p0, p1;
        plate_t p;
        if (disc_xml_elem(xml + c0, c1 - c0, "LicensePlateInfo", 0, NULL, &p0, &p1, NULL) == 0 &&
            plate_info(xml + c0 + p0, p1 - p0, id, &p) == 0 && !seen(out, n, &p))
            out[n++] = p;
        from = after;
    }
    if (n) return n;
    /* None in an Object: anywhere (a vendor's layout). */
    from = 0;
    while (n < max && disc_xml_elem(xml, len, "LicensePlateInfo", from, NULL, &c0, &c1, &after) == 0) {
        plate_t p;
        if (plate_info(xml + c0, c1 - c0, NULL, &p) == 0 && !seen(out, n, &p)) out[n++] = p;
        from = after;
    }
    return n;
}

/* ---- objects' boxes --------------------------------------------------------------------- */

static int num_attr(const char *x, size_t len, const char *el, const char *attr, double *v)
{
    char b[32];
    if (disc_xml_attr(x, len, el, attr, b, sizeof b, NULL) < 0 || !b[0]) return -1;
    char *end;
    *v = strtod(b, &end);
    return end == b ? -1 : 0;
}

static int class_type(const char *x, size_t len)
{
    size_t c0, c1;
    if (disc_xml_elem(x, len, "Class", 0, NULL, &c0, &c1, NULL) < 0) return REC_EV_MOTION;
    char t[48];
    if (disc_xml_text(x + c0, c1 - c0, "Type", t, sizeof t, NULL) < 0 || !t[0]) return REC_EV_MOTION;
    static const struct {
        const char *name;
        int         type;
    } k[] = {
        { "Human", REC_EV_HUMAN },     { "Person", REC_EV_HUMAN },    { "Face", REC_EV_FACE },
        { "Vehicle", REC_EV_VEHICLE }, { "Vehical", REC_EV_VEHICLE }, { "Car", REC_EV_VEHICLE },
        { "Bus", REC_EV_VEHICLE },     { "Truck", REC_EV_VEHICLE },   { "Bike", REC_EV_VEHICLE },
        { "Motorcycle", REC_EV_VEHICLE }, { "Bicycle", REC_EV_VEHICLE }, { "LicensePlate", REC_EV_PLATE },
        { "Animal", REC_EV_ANIMAL },   { "Dog", REC_EV_ANIMAL },      { "Cat", REC_EV_ANIMAL },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
        if (!strcasecmp(t, k[i].name)) return k[i].type;
    return 0;
}

int onvif_objects_parse(const char *xml, size_t len, onvif_obj_t *out, int max)
{
    if (!xml || !len || max <= 0 || !memmem(xml, len, "BoundingBox", 11)) return 0;
    double tx = 0, ty = 0, sx = 1, sy = 1;
    size_t t0, t1;
    if (disc_xml_elem(xml, len, "Transformation", 0, NULL, &t0, &t1, NULL) == 0) {
        const char *x = xml + t0;
        size_t l = t1 - t0;
        if (num_attr(x, l, "Translate", "x", &tx) < 0) tx = 0;
        if (num_attr(x, l, "Translate", "y", &ty) < 0) ty = 0;
        if (num_attr(x, l, "Scale", "x", &sx) < 0) sx = 1;
        if (num_attr(x, l, "Scale", "y", &sy) < 0) sy = 1;
    }
    int n = 0;
    size_t from = 0, c0, c1, after;
    while (n < max && disc_xml_elem(xml, len, "Object", from, NULL, &c0, &c1, &after) == 0) {
        from = after;
        const char *x = xml + c0;
        size_t l = c1 - c0;
        double le, to, ri, bo;
        if (num_attr(x, l, "BoundingBox", "left", &le) < 0 || num_attr(x, l, "BoundingBox", "top", &to) < 0 ||
            num_attr(x, l, "BoundingBox", "right", &ri) < 0 || num_attr(x, l, "BoundingBox", "bottom", &bo) < 0)
            continue;
        int type = class_type(x, l);
        if (!type) continue;
        /* into the frame, then from (-1..1, y up) to fractions from the top left */
        double fx0 = (le * sx + tx + 1) / 2, fx1 = (ri * sx + tx + 1) / 2;
        double fy0 = (1 - (to * sy + ty)) / 2, fy1 = (1 - (bo * sy + ty)) / 2;
        if (det_box_corners(&out[n].box, fx0, fy0, fx1, fy1, 1, 1) < 0) continue;
        out[n++].type = type;
    }
    return n;
}

int plate_onvif_rtpmap(const char *enc)
{
    if (!enc) return 0;
    while (*enc == ' ') ++enc;
    /* The media type's name, as some cameras write it whole. */
    if (!strncasecmp(enc, "application/", 12)) enc += 12;
    size_t n = strcspn(enc, "/ \r\n");
    return (n == 18 && !strncasecmp(enc, "vnd.onvif.metadata", 18)) ||
           (n == 16 && !strncasecmp(enc, "x-onvif-metadata", 16));
}

/* ---- RTP --------------------------------------------------------------------------------- */

void plate_depay_init(plate_depay_t *d) { memset(d, 0, sizeof *d); }

void plate_depay_free(plate_depay_t *d)
{
    free(d->buf);
    memset(d, 0, sizeof *d);
}

int plate_depay_push(plate_depay_t *d, const uint8_t *pkt, size_t n, const char **doc, size_t *len)
{
    if (n < 12 || (pkt[0] >> 6) != 2) return -1;
    size_t off = 12 + (size_t)(pkt[0] & 0x0F) * 4;
    if (pkt[0] & 0x10) {                                /* header extension */
        if (n < off + 4) return -1;
        off += 4 + (size_t)(pkt[off + 2] << 8 | pkt[off + 3]) * 4;
    }
    size_t end = n;
    if (pkt[0] & 0x20) {                                /* padding */
        if (!pkt[n - 1] || pkt[n - 1] > n - off) return -1;
        end -= pkt[n - 1];
    }
    if (off > end) return -1;
    int marker = pkt[1] & 0x80;
    uint16_t seq = (uint16_t)(pkt[2] << 8 | pkt[3]);
    /* A lost packet spoils the document it fell in. */
    if (d->have_seq && seq != (uint16_t)(d->seq + 1)) d->broken = 1;
    d->seq = seq;
    d->have_seq = 1;
    size_t pl = end - off;
    if (!d->broken) {
        if (d->len + pl + 1 > PLATE_DOC_MAX) {
            d->broken = 1;
        } else if (d->len + pl + 1 > d->cap) {
            size_t cap = d->cap ? d->cap : 4096;
            while (cap < d->len + pl + 1) cap *= 2;
            char *b = realloc(d->buf, cap);
            if (!b) {
                d->broken = 1;
            } else {
                d->buf = b;
                d->cap = cap;
            }
        }
        if (!d->broken) {
            memcpy(d->buf + d->len, pkt + off, pl);
            d->len += pl;
        }
    }
    if (!marker) return 0;
    int whole = !d->broken && d->len > 0;
    if (whole) {
        d->buf[d->len] = 0;
        *doc = d->buf;
        *len = d->len;
        ++d->docs;
    } else {
        ++d->dropped;
    }
    d->len = 0;
    d->broken = 0;
    return whole;
}
