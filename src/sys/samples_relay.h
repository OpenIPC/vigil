/* Sending the cameras' detections to the OpenIPC Club as samples to train
 * models on (samples.h, docs/samples.md): its own thread, which enrols the
 * recorder with samples.code and then sends what is worth it. */
#ifndef SAMPLES_RELAY_H
#define SAMPLES_RELAY_H

#include <stddef.h>

void samples_relay_start(void);
void samples_relay_stop(void);
/* GET /api/v1/samples: whether it is on and enrolled, what it is doing,
 * and today's counts. malloc()ed JSON. */
char *samples_relay_status_json(void);

#endif
