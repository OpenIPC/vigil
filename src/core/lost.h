/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost.h — when did a thing go: a box drawn round it on a recorded
 * picture, compared with the camera's recording over a stretch of time
 * (docs/recording.md "Lost things"). The core of it, any host: what a
 * picture holds at the box, how two such compare, and the changes that
 * last. Pictures come from the caller (the app's search decodes the
 * recording's keyframes, lost_job.h).
 *
 * A sample is the box's picture and a ring round it, LOST_G x LOST_G cells
 * of averaged luma over the box grown by a quarter of its size on every
 * side, the box itself the middle LOST_IN x LOST_IN, and whether the
 * picture has colour (an infrared night picture has none).
 *
 * Two samples compare by their structure, not their brightness: the
 * luma's correlation with the mean and contrast taken out (ZNCC), and the
 * gradients' correlation, so a scene lit more or less, or the camera's
 * exposure moving, is the same scene. The box is matched a few cells
 * either way (the camera shaken, a mount sagging). The ring compares the
 * same way; light that changes changes the ring as much as the box, a
 * thing taken changes the box alone, so the score is the box's change
 * less most of the ring's.
 *
 * The scan takes the samples in time order and reports changes that last
 * (LOST_PERSIST_US): someone standing in front of the thing for a minute
 * is no change. Each colour mode has its reference: the one drawn on, and
 * for the other mode the first picture in it while the thing was there
 * (a change across a day/night switch is reported as such: the two are
 * not compared). The newest sample like the reference is a reference too,
 * so the sun moving through the day does not add up to a change.
 */
#ifndef LOST_H
#define LOST_H

#include <stddef.h>
#include <stdint.h>

#define LOST_G       48                 /* cells a side, box and ring */
#define LOST_IN      32                 /* the box's cells a side, in the middle */
#define LOST_OFF     ((LOST_G - LOST_IN) / 2)
#define LOST_SHIFT   2                  /* the box matched this many cells either way */
#define LOST_PERSIST_US (90ull * 1000000ull)   /* a change lasts this long to count */
#define LOST_CAND_MAX 32

/* A cell: outside the picture, in it, in it but washed out to white
 * (its shape is what is left there, its colour is gone). */
enum { LOST_CELL_OUT, LOST_CELL_IN, LOST_CELL_WHITE };

/* The box, fractions of the picture (0..1). */
typedef struct {
    float x, y, w, h;
} lost_box_t;

typedef struct {
    uint8_t l[LOST_G * LOST_G];         /* mean luma a cell; once finished, its detail: how far
                                         * it is from the cells round it, 128 the same */
    int8_t  u[LOST_G * LOST_G], v[LOST_G * LOST_G];     /* its colour, 0, 0: grey */
    int16_t gx[LOST_G * LOST_G], gy[LOST_G * LOST_G];
    uint8_t in[LOST_G * LOST_G];        /* LOST_CELL_* */
    uint8_t mono;                       /* no colour: a night picture */
    uint8_t tint;                       /* the whole picture in one strong colour (infrared on
                                         * a sensor that shows it red) */
    uint8_t colour;                     /* u, v are filled */
    uint8_t valid;
} lost_sample_t;

/* A sample's detail and gradients, once its cells (l, u, v, in) and what
 * is known of the picture's colour are filled: the picture is read
 * outside the core (src/app/lost_pic.c, which pixels never leave). Once
 * a sample: `l` is changed. Marks it valid. */
void lost_sample_finish(lost_sample_t *s);

#define LOST_NO_COLOUR (-2.0f)
typedef struct {
    float box, ring;                    /* dissimilarity 0 (same) .. 1 */
    float colour;                       /* the box's colours' likeness, -1..1; LOST_NO_COLOUR:
                                         * not to be judged by */
    float score;                        /* the box's change less the ring's share, 0..1; more
                                         * for other colours, less for the same */
    int   dx, dy;                       /* the shift that matched best */
} lost_cmp_t;
void lost_compare(const lost_sample_t *ref, const lost_sample_t *s, lost_cmp_t *out);
/* The gradients' likeness of the two boxes alone, -1..1: what a picture
 * of another colour mode still shares. */
float lost_structure(const lost_sample_t *a, const lost_sample_t *b);

enum {
    LOST_GONE = 1,                      /* unlike the reference from then on */
    LOST_BACK,                          /* like it again */
    LOST_MODE,                          /* changed across a day/night switch */
};

typedef struct {
    int      kind;                      /* LOST_* */
    uint64_t before_us;                 /* the last picture as it was */
    uint64_t after_us;                  /* the first as it became */
    float    score;                     /* how sure, 0..1: the list's order */
    int      gap;                       /* nothing recorded between the two */
    int      mono;                      /* in the night's colour mode */
} lost_cand_t;

enum { LOST_START_UNKNOWN, LOST_START_LIKE, LOST_START_UNLIKE };

typedef struct {
    float    t_hi, t_lo;                /* a score above: unlike; below: like */
    uint64_t persist_us;                /* a change lasts this long (0: LOST_PERSIST_US) */
    int      start;                     /* LOST_START_*: what the first samples are known to be
                                         * (a closer look at a change found), else found from them */
} lost_opts_t;

typedef struct lost_scan lost_scan_t;
/* A scan against `ref` (the picture drawn on); `o` NULL: the defaults. */
lost_scan_t *lost_scan_new(const lost_sample_t *ref, const lost_opts_t *o);
/* What a sample was taken for. */
enum { LOST_CLS_LIKE, LOST_CLS_UNLIKE, LOST_CLS_UNSURE, LOST_CLS_SKIP, LOST_CLS_GAP };
/* The next sample, at `t_us` (later than the one before); NULL: nothing
 * recorded there. Returns LOST_CLS_*, with its score (*score, may be
 * NULL; 0 where none was taken). */
int  lost_scan_feed(lost_scan_t *s, uint64_t t_us, const lost_sample_t *smp, float *score);
/* The changes found, most sure first, at most `max`; how many. */
int  lost_scan_result(lost_scan_t *s, lost_cand_t *out, int max);
/* The reference a change was judged against (for a closer look at it:
 * a scan of its own from there). */
const lost_sample_t *lost_scan_ref_of(const lost_scan_t *s, int i);
/* What the scan has seen: samples, gaps, colour mode switches. */
void lost_scan_counts(const lost_scan_t *s, int *samples, int *gaps, int *switches);
void lost_scan_free(lost_scan_t *s);

/* The box as 4 bytes 0..255 (x, y, w, h), what /ai/thumb takes; and back. */
void lost_box_bytes(const lost_box_t *b, uint8_t out[4]);
int  lost_box_parse(const char *hex8, lost_box_t *b);

#endif /* LOST_H */
