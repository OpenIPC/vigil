/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hik_xml.h — an ISAPI document read by path and changed in place: what
 * is not set stays byte for byte as the device gave it, elements vigil
 * knows nothing of among them. Pure; takes untrusted bytes with their
 * length and never reads past them.
 *
 * A path names direct children, by their local names whatever the prefix:
 * "Video/SmartCodec/enabled" from the root element, "LineItem[2]/id" the
 * third LineItem (counted from 0). */
#ifndef HIK_XML_H
#define HIK_XML_H

#include <stddef.h>

/* An element inside a document: from its '<' past its end, and what is
 * between its tags (in_n 0 for <a/>). p NULL: none. */
typedef struct {
    const char *p, *in;
    size_t      n, in_n;
} hx_el_t;

/* A document of its own, NUL-terminated. Zero: none. */
typedef struct {
    char  *s;
    size_t n;
} hx_doc_t;

/* What a device answers is not trusted to be short: a longer document is
 * none, and of a list's items no more than so many are counted. */
#define HX_DOC_MAX (256 << 10)
#define HX_MANY    64
/* 0, -1 (not XML with an element, too long, out of memory). */
int  hx_doc_set(hx_doc_t *d, const char *xml, size_t len);
void hx_doc_free(hx_doc_t *d);

/* Its root element; e->p NULL when it has none. */
hx_el_t hx_root(const hx_doc_t *d);
/* The element at `path` of `e` ("" itself). */
hx_el_t hx_at(hx_el_t e, const char *path);
/* How many children named `name` it has; HX_MANY at most. */
int     hx_count(hx_el_t e, const char *name);
/* Its name is `name`. */
int     hx_is(hx_el_t e, const char *name);

/* The text at `path`, entities decoded, white space around it left out:
 * 0, -1 none or too long (`out` ""). */
int hx_text(hx_el_t e, const char *path, char *out, size_t cap);
/* A whole number there; `none` when it is not one. */
int hx_num(hx_el_t e, const char *path, int none);
/* "true" or "1": 1, "false", "0": 0, -1 none or another. */
int hx_bool(hx_el_t e, const char *path);
/* Attribute `name` of the element at `path`: as hx_text. */
int hx_attr(hx_el_t e, const char *path, const char *name, char *out, size_t cap);

/* Into the document, `path` from its root: 1 changed, 0 it was so
 * already, -1 no such element, or out of memory. */
int hx_set(hx_doc_t *d, const char *path, const char *text);
int hx_set_num(hx_doc_t *d, const char *path, int v);
int hx_set_bool(hx_doc_t *d, const char *path, int v);
/* What is between its tags, as XML. */
int hx_set_xml(hx_doc_t *d, const char *path, const char *xml);
/* `xml` as its last child; right after the element at `path`. */
int hx_append(hx_doc_t *d, const char *path, const char *xml);
int hx_after(hx_doc_t *d, const char *path, const char *xml);
int hx_remove(hx_doc_t *d, const char *path);

/* ---- places ---- */

/* The grid a document counts in (its normalizedScreenSize, else w0 x h0):
 * its heights are from the picture's bottom edge. vigil's places are
 * 0..HX_COORD from the top left. */
#define HX_COORD 10000
void hx_screen(hx_el_t v, int w0, int h0, int *w, int *h);
int  hx_from_x(int v, int w);
int  hx_from_y(int v, int h);
int  hx_to_x(int v, int w);
int  hx_to_y(int v, int h);
/* A list's points (<item><positionX/><positionY/></item>) in vigil's
 * places: how many, at most `max`; 0 when one cannot be read. */
int  hx_points(hx_el_t list, const char *item, int w, int h, int (*xy)[2], int max);
/* As XML, what is between the list's tags; 0, -1 it does not fit. */
int  hx_points_xml(const char *item, int w, int h, const int (*xy)[2], int n, char *out, size_t cap);

#endif /* HIK_XML_H */
