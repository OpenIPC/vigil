# Training samples

The cameras' detections worth learning from, sent to the OpenIPC Club, where
OpenIPC's training machines label them with larger models and train better
models from them: plate reading,
people and vehicles, especially at night. Off unless `samples.enabled`.

## Turning it on

1. At openipc.org/club, signed in, get an enrolment code (`data-xxxx-xxxx`).
2. **Settings > Training samples**: on, and the code. Within a few seconds the
   recorder enrols with the code and the Club gives it a key of its own
   (`samples.token`, sealed in the settings file like the mail password).
   The code is spent and cleared.
3. On your club page you see the recorder, what it sent, and can revoke it or
   delete everything it sent. A revoked recorder's key is cleared, and it
   sends nothing until it is enrolled again.

`GET /api/v1/samples` and the log say what it is doing.

## What is sent, and when

A detection the recorder keeps (the images share, `record.images_pct`) is
sent as it is kept, when:

- the camera only **guessed** a plate (`unconfirmed`), or was **unsure**
  (its confidence under 60 %);
- it is one camera's **random** one of the hour, so the samples are not only
  the hard cases.

Nobody labels them here: the Club labels them with larger models.

Each is sent once, with its frame (up to 512 KB) and, for a plate, its crop
(up to 256 KB). `samples.budget_mb` caps a day; the Club also caps a day per
recorder and answers 429 when it is reached.

**The pictures are not blurred.** Plates and people are what the models must
learn to read and find, so samples show the cars and people your cameras saw.
No one at OpenIPC reviews or labels them: its training machines label them
with larger models. They are never published.

## The format

The Club's generic sample: `sample.json`, `frame.jpg`, `regions/1.jpg`.

- **Stages:** a detection is a `boxes` stage on the frame. A plate adds a
  `text` stage on its crop, the box's child.
- **Model:** the cameras do not say which model found it. So a stage's model
  is `onboard-<kind>` (`onboard-plate-box`, `onboard-plate-text`,
  `onboard-human`), and its one "file" is a hash of what the camera calls
  its detector (`CarPlate`, `HumanDetection`). That groups one kind of
  camera's detections, and nothing more.

Samples are sent over HTTPS only. `samples.server`, a test's own server, is
the one place plain HTTP is allowed.
