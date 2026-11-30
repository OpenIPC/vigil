/* Samples to train the cameras' models on (docs/samples.md): the cameras'
 * detections this recorder keeps (ai_img.h), with what their owner said
 * of them, sent to the OpenIPC Club when `samples.enabled`, in the Club's
 * generic format -- a frame and the stages that ran on it.
 *
 * The cameras' own detectors are not named by a manifest here: a stage's
 * model is "onboard-<kind>", its one "file" a hash of what the camera calls
 * its detector (the record's `detect`), so samples of one camera's detector
 * group together at the Club.
 *
 * Here: owners' labels, which detections are worth sending, and
 * sample.json. The sending is src/sys/samples_relay.c. */
#ifndef SAMPLES_H
#define SAMPLES_H

#include <stddef.h>
#include <stdint.h>

#include "ai_img.h"

/* What the owner said of a detection: right, wrong (not a <kind> at all),
 * and for a plate the text it really is. */
typedef enum { SAMPLE_LABEL_NONE = 0, SAMPLE_LABEL_RIGHT, SAMPLE_LABEL_WRONG } sample_verdict_t;

typedef struct {
    uint64_t         id;               /* the detection (ai_img id) */
    sample_verdict_t verdict;
    char             plate[AI_TEXT];   /* the right text; "" not said */
} sample_label_t;

/* `l` added to the day's labels (<root>/YYYY/MM/DD/labels); the last one
 * for an id is the one in force. 0, or -1. */
int sample_label_put(const char *root, const sample_label_t *l);
/* The day's labels in force, into a malloc()ed array; how many, -1. */
int sample_labels_read(const char *root, int ymd, sample_label_t **out);
/* The label of `id` among `ls`, NULL none. */
const sample_label_t *sample_label_of(const sample_label_t *ls, int n, uint64_t id);
/* "right", "wrong", "" */
const char *sample_verdict_name(sample_verdict_t v);
sample_verdict_t sample_verdict_of(const char *name);

/* Why a detection is worth sending, "" when it is not: the owner labelled
 * it ("labelled"); a plate the camera only guessed, or a detection it was
 * unsure of ("uncertain"); `random_due` the hour's random one ("random"). */
const char *sample_why(const ai_img_rec_t *r, const sample_label_t *l, int random_due);

/* sample.json for detection `r`: its frame (when `frame_sent`) and the
 * stages -- boxes on the frame, and for a plate the camera's text on its
 * crop (regions/1.jpg, when `target_sent`) -- with the owner's label as the
 * Club's labels. malloc()ed, NULL on failure. */
char *sample_json(const ai_img_rec_t *r, const sample_label_t *l, const char *why, int frame_sent,
                  int target_sent, const char *device_soc);

#endif
