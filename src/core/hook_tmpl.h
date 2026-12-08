/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hook_tmpl.h — a webhook's URL and body (config hooks[], docs/api.md
 * "Webhooks"): the alarm's values put into the templates, pure.
 *
 * A placeholder is a name in braces: {camera} {name} {event} {label}
 * {state} {time} {iso_time} {detail} {device} {id}. A brace that starts no
 * known name is copied as it is, so JSON's own braces stay. Each value is
 * escaped for where it goes: URL-encoded in the URL, JSON-escaped (for the
 * inside of a JSON string) in the body. */
#ifndef HOOK_TMPL_H
#define HOOK_TMPL_H

#include <stddef.h>
#include <time.h>

typedef struct hook_vars {
    unsigned    id;                 /* the alarm's number */
    int         camera;             /* 1-based; 0 the recorder's own */
    const char *name;               /* the camera's name ("" none) */
    const char *event;              /* alarm_src_keys: "motion" */
    const char *label;              /* "Motion" */
    const char *state;              /* "start" | "stop" */
    time_t      time;
    const char *detail;
    const char *device;             /* this recorder's host name */
} hook_vars_t;

typedef enum { HOOK_ESC_URL, HOOK_ESC_JSON } hook_esc_t;

/* `tmpl` with the placeholders put in, into `out`. 0; -1 when it did not
 * fit (`out` then holds what did). */
int hook_render(const char *tmpl, const hook_vars_t *v, hook_esc_t esc, char *out, size_t cap);

/* The body of a hook without a template: the alarm as JSON, malloc'd. */
char *hook_default_body(const hook_vars_t *v);

/* The content type of a body: application/json when it starts (past
 * white space) with { or [, else text/plain. */
const char *hook_content_type(const char *body);

#endif
