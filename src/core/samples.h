/* Samples to train the cameras' models on (docs/samples.md): the cameras'
 * detections this recorder keeps (ai_img.h), sent to the OpenIPC Club when
 * `samples.enabled`, in the Club's
 * generic format -- a frame and the stages that ran on it.
 *
 * The cameras' own detectors are not named by a manifest here: a stage's
 * model is "onboard-<kind>", its one "file" a hash of what the camera calls
 * its detector (the record's `detect`), so samples of one camera's detector
 * group together at the Club.
 *
 * Here: which detections are worth sending, and sample.json. The sending is
 * src/sys/samples_relay.c. */
#ifndef SAMPLES_H
#define SAMPLES_H

#include <stddef.h>
#include <stdint.h>

#include "ai_img.h"

/* Why a detection is worth sending, "" when it is not: a plate the camera
 * only guessed, or a detection it was unsure of ("uncertain"); `random_due`
 * the hour's random one ("random"). Nobody labels them: the Club's teachers
 * do. */
const char *sample_why(const ai_img_rec_t *r, int random_due);

/* sample.json for detection `r`: its frame (when `frame_sent`) and the
 * stages -- boxes on the frame, and for a plate the camera's text on its
 * crop (regions/1.jpg, when `target_sent`). malloc()ed, NULL on failure. */
char *sample_json(const ai_img_rec_t *r, const char *why, int frame_sent, int target_sent,
                  const char *device_soc);

#endif
