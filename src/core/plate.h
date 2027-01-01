/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plate.h — licence plates the cameras read (docs/api.md, Licence plates).
 *
 * A camera that reads the plate of a vehicle it detects says so in its
 * ONVIF analytics metadata (plate_onvif.h: the RTSP metadata track), in
 * a feed of its own (plate_majestic.h, OpenIPC majestic's) or in the AI
 * pushes of its NETIP connection, with pictures (ai_push.h, ai_img.h). Whoever hears
 * one reports it here (plate_report: any thread); this hub
 *
 *   - cleans the text: valid UTF-8 only, no control characters, white
 *     space squeezed, at most PLATE_TEXT - 1 bytes on a character's
 *     boundary. Letters stay as the camera sent them: a Russian plate's
 *     are Cyrillic (А123ВС 77) and are kept so;
 *   - makes each plate one event: the same plate (plate_norm: case, the
 *     Latin and Cyrillic look-alikes and the spaces do not count) from the
 *     same camera is one event for as long as it is seen again within
 *     PLATE_SAME_S of the last time. A camera repeats a plate for every
 *     frame its vehicle is tracked, or for every read that agrees;
 *   - tells the log, the events ring (events_push_plate: the API's
 *     WebSocket, the screen's toast) and its subscribers (the recording
 *     store's event log, the pictures on events, the alarm rules), on the
 *     reporting thread, in order.
 *
 * Plates are matched (plate_match) by their normalized form: upper case,
 * the twelve Cyrillic letters a Russian plate may have (А В Е К М Н О Р С
 * Т У Х, the ones with a Latin look-alike, by design of the plates)
 * folded into their Latin twins, spaces, dashes and dots left out. So a
 * search typed on a Latin keyboard ("a123bc") finds "А123ВС 77".
 */
#ifndef PLATE_H
#define PLATE_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define PLATE_TEXT     24           /* bytes with the NUL: the event log's room (rec_fmt.h) */
#define PLATE_COUNTRY  4            /* "RU", "RUS" */
#define PLATE_KIND     12           /* ONVIF PlateType: "Normal", "Police", "Diplomat", "Temporary" */
#define PLATE_OBJECT   24
#define PLATE_SAME_S   30           /* the same plate from the same camera, seen again within: one event */
#define PLATE_SEEN_MAX 128          /* plates remembered for that, every camera's */
#define PLATE_SUBS     6

typedef enum {
    PLATE_SRC_ONVIF = 0, PLATE_SRC_MAJESTIC, PLATE_SRC_API, PLATE_SRC_NETIP, PLATE_SRC_RECORDER, PLATE_SRC_N
} plate_src_t;
/* "onvif", "majestic", "api", "netip" (a NETIP camera's AI push, ai_push.h),
 * "recorder" (read by the recorder itself, recdet.h). */
const char *plate_src_name(plate_src_t s);

typedef struct plate {
    int         ch;                 /* 0-based */
    uint64_t    time_us;            /* wall clock; 0: plate_report sets it (the recorder's, now) */
    char        text[PLATE_TEXT];   /* UTF-8, as the camera wrote it */
    char        country[PLATE_COUNTRY];
    char        kind[PLATE_KIND];
    int         conf;               /* 0..100; -1 not said */
    char        object[PLATE_OBJECT]; /* the camera's id of the vehicle; "" */
    plate_src_t src;
    /* The camera reported it without a confirmed read: the best guess for a
     * vehicle none of whose reads was sure enough (OpenIPC majestic). Kept
     * and shown, marked; it raises no plate alarm (alarm.c), since a guess
     * can match a listed plate the vehicle does not have. */
    int         unconfirmed;
    /* The recorder's own read of a plate a camera reported already, within
     * the same event (plate_dedup's 2): told for the recorder's rule
     * (rec_plate) alone, every other subscriber passes it over. */
    int         again;
} plate_t;

/* ---- the text (pure) -------------------------------------------------------- */

/* `in` (n bytes, any) as plate text into `out`: valid UTF-8 sequences
 * kept, anything else dropped, runs of white space one space, trimmed,
 * cut on a character's boundary. The length. */
size_t plate_clean(const char *in, size_t n, char *out, size_t cap);

/* The form plates are compared in: upper case, the Cyrillic look-alikes
 * as Latin letters, other Cyrillic letters upper case (UTF-8), white
 * space, '-', '.', '_' and '|' left out. The length. */
size_t plate_norm(const char *in, char *out, size_t cap);

/* Does `plate` hold `query` (both as plate_norm makes them; in `query`,
 * '?' stands for any one character)? With a '*' in it (any number of
 * characters, none too) the query is the whole plate's pattern: "A*77"
 * starts with A and ends with 77. An empty query matches every plate. */
int plate_match(const char *plate, const char *query);

/* Is `plate` one of `list` ("А123ВС77, K777OO": whole plates as
 * plate_match compares them, '?' any one character, '*' any number)? */
int plate_listed(const char *plate, const char *list);

/* ---- one event per plate (pure) --------------------------------------------- */

typedef struct {
    struct {
        int      ch;
        char     norm[PLATE_TEXT * 2];
        uint64_t last_us;
        int      unconfirmed;   /* seen only as the camera's guess so far */
        int      rec_told;      /* a confirmed read of the recorder's own told in this event */
    } seen[PLATE_SEEN_MAX];
    int n;
} plate_dedup_t;

/* 1 when plate `p` (its ch, text, time_us) is a new event; 0 when it is
 * the one seen last within PLATE_SAME_S (its time remembered as the
 * latest sighting either way). A confirmed read of a plate seen so far only
 * as an unconfirmed guess is a new event: it is the one the alarm rules
 * wait for. 2: the same event, but the recorder's first confirmed read of
 * a plate a camera reported (PLATE_SRC_RECORDER): its own rule fires on
 * every plate it reads, whoever read it first. */
int plate_dedup(plate_dedup_t *d, const plate_t *p);

/* ---- the hub ----------------------------------------------------------------- */

typedef void (*plate_fn)(void *user, const plate_t *p);

/* A plate read by channel p->ch's camera. 1 told (a new event), 0 the same
 * as one told already, -1 not a plate (no text, a bad channel). Any thread. */
int plate_report(const plate_t *p);

/* A subscriber, called on the reporting thread for each new plate, one at
 * a time and in order; quick, and it must not report plates itself. Its
 * id (>= 0), or -1 when PLATE_SUBS are taken. After unsubscribe returns,
 * `fn` is not running and is not called again. */
int  plate_subscribe(plate_fn fn, void *user);
void plate_unsubscribe(int id);

/* Forget the plates seen (tests). */
void plate_reset(void);

#endif /* PLATE_H */
