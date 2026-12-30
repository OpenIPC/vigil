# Recorder detection

On a board with a neural-network engine, the recorder looks at the cameras
itself and reports people, vehicles and animals (and faces on the people,
where the board has the face model) as if the camera had said so.
This is for cameras that detect nothing on their own, or detect it badly. The
settings are on **Events > Recorder events** ([ui.md](ui.md#events)), the web's
page of the same name, and in the configuration: Recorder events' rules
(`alarm_rules`, `rec_human`, `rec_vehicle`, `rec_animal`, `rec_face`) and per camera
`cameras[].rec_detect`, `rec_sensitivity`, `rec_ignore` ([api.md](api.md)).

## What it looks for

The switches are the truth. A camera is looked at for exactly the kinds
whose rule in force for it (the camera's own, else every camera's) is
enabled: Person (`rec_human`), Vehicle (`rec_vehicle`), Animal
(`rec_animal`), and Face (`rec_face`) where the board has the face model
([Faces](#faces)), and Plate read (`rec_plate`) where it reads plates. Only
those kinds are asked of the engine (`hal_det_look`'s `kinds`), so a camera
with only Person on reports no vehicles; a kind switched on whose model the
recorder does not have (no face model, no plate set) is not looked for, and
a camera with only such kinds on is not decoded for nothing (the page shows
those rows greyed, to be switched off, each with why: no face model, and
whether nvtnpu-models has published one, as the last Check GitHub found;
too little memory set aside for plates, which no download mends; the
chosen plate set not installed; its networks refused). A rule's
actions stay its own, inside the kind, as Camera events' are.

There is no separate list of kinds per camera to keep in step: the rules
already say per camera and for every camera, and they are what the page
shows. What is kept in step is the rate. On every write (`recdet_sync`, in
the configuration store, so the screen, the web and the API alike):

- a kind switched on for a camera at `off` makes it `normal`;
- its last kind switched off makes it `off`;
- `rec_detect: off` written while kinds are on switches them off (the
  camera's own rules, disabled);
- a rate written for a camera with no kind on switches Person, Vehicle and
  Animal on (not Face: it costs engine time of its own), all three or
  none;
- any other rate stays the one chosen.

A rule this switches on never arms more than listing the event: a rate is
the cameras' to write (`cameras` permission) and what a rule does is the
alarm rules' (`system`). A kind switched on through a rate gets a rule of
its own that only lists it, and where the camera's own rule for it is off
with actions (a message, a mail, a recording, ...) nothing is switched on:
the camera looks for all three anyway, as with no kind on, and the rule
stays off until it is switched on in Events > Recorder events. Where the
rules are full, nothing is half done either: none of the three, or (a rate
set to `off`) the camera stops looking with its switches left as they
are.

A whole configuration (an import, a whole document) and a file loaded are
put in step with themselves. A file from before the switches chose the
kinds:

- a camera that looked (`rec_detect` not `off`) with no kind on keeps
  looking for all three: it gets rules of its own for them, which only list
  the events, as they were (if its own rule for one is off with actions,
  it still looks for all three, without them);
- a camera that did not look but had a kind on (say every camera's Person)
  keeps not looking: those kinds are switched off for it.

So nobody's setup starts or stops looking at a camera by the upgrade, and
the file is rewritten in the new form.

**Classes.** A kind is made of the network's classes (below): Vehicle of
bicycle, car, motorcycle, bus and truck, Animal of cat and dog, Person of
one. Per camera, `rec_ignore` lists the classes its kinds leave out
(`bus,truck`): a find of one of them is no event. Empty, the default, is
every class, and a class a later network adds is reported until it is left
out. Only classes of a kind with several may be listed, never all of a
kind (that is the kind's switch). The names are the network's class table
(`yolo_classes`, `src/core/yolo.c`), which the check, the screen and the
web (`GET /api/v1/ai/recorder`, `classes`) all take; a kind without
classes, such as plates, has nothing to tick.

## What happens

- **Per camera, how often it looks** (`rec_detect`):
  - `low`: once a second;
  - `normal`: 4 times a second;
  - `high`: 8 times a second;
  - an older file's `motion` (4 a second while the camera reported motion) is read as
    `normal` and written so: every rate waits for something to move (the motion gate,
    below), and also where the camera sends no motion alarms;
  - `off`: never (the default; and while no kind is switched on for it).
- **How sure it must be** (`rec_sensitivity`), as the network's class score:
  - `low`: 60;
  - `normal`: 45;
  - `high`: 30.
- **What it looks at:** the camera's sub-stream (the main stream when it has
  none), taken through a stream tap (`stream_tap.h`). The platform decodes it on
  a decoder of its own, so what the screen shows, or whether the camera is on
  screen at all, does not matter.
- **One engine for every camera.** Each camera earns looks at its rate; the
  one owed the most goes next. When the cameras ask for more than the engine
  has, each gets its share of what there is, and the page says so.
- **The events are the camera's own.** What a look finds is reported through
  `cam_event_report` (origin `recorder`) as the camera's `human`, `vehicle`
  and `animal` events. They are recorded in the event log, start motion
  recording, take snapshots, are found by Search and counted by the AI
  statistics, exactly as the camera's would be. A report holds its event for
  `CHANNEL_EVENT_HOLD` (5 s), so a person standing there is one event, not
  four a second.
- **The rules are separate.** The alarm engine sends these events to their own
  sources, `rec_human`, `rec_vehicle`, `rec_animal`, `rec_face` and
  `rec_loiter` (`rec_plate` is reserved for plates read by the recorder). So Recorder events' rules arm and
  act independently of Camera events'. A rule outside its armed hours still
  has its kind looked for: the events are shown and listed, the actions not
  run.

## Loitering

A person or a vehicle **staying** in an area of a camera's picture longer
than a set time (Events > Recorder events, Loitering; `src/core/loiter.c`).

- **Switched on** like the other rows: the `rec_loiter` rule of the
  camera (or every camera's) enabled. Like Face, it makes the camera
  looked at for people and vehicles whether or not Person and Vehicle are
  on; those are then not reported unless their own switches are.
- **Its settings** are the camera's, in the row's Stay editor:
  `cameras[].loiter_s` (5..3600 s, default 30), `loiter_kinds` (`both`,
  `people`, `vehicles`) and `loiter_area` (`x,y,w,h` fractions, drawn on
  the camera's picture; empty, the whole picture). A person is in the
  area when their feet are (the bottom middle of the box: a tall box
  reaching into the area from outside is not in it), a vehicle when its
  middle is.
- **Tracking.** Each look's people and vehicles are followed from one
  look to the next by where their boxes are: the pairs that overlap most
  first (at least 0.15 of their union), else a box whose centre is within
  three quarters of the track's larger side and whose size is within 4x
  (one look a second lets a walking person move past their own width);
  never across classes. A find seen once and missed by the next look is a
  false one and goes. A track's clock starts when it is first in the area
  and stops when it has been out of it for 3 s (a step out and back is
  the same stay). A track is gone when two whole looks missed it and 4 s
  have passed, or when nothing saw it for 15 s. The motion gate still
  looks at a still picture every 3 s, so someone standing still keeps
  their track. Times are the detection thread's monotonic clock, not a
  count of looks: the gate makes looks irregular.
- **The event.** A track whose clock reaches the time is loitering: the
  camera's `loitering` event (origin `recorder`, store type 14, `CH_EV_LOITER`),
  reported with every look while it stays, so one stay is one event as
  long as the stay; its detail says who and how long ("person 45 s"). It
  goes to its own alarm rule (`rec_loiter`: switch, schedule, actions, as
  the other rows), is recorded in the event log, found by Event search
  (kind Loitering), counted by Activity, its box kept in the boxes' log
  and the people's or vehicles' heatmap.
- **Without the recorder's looks**, where the camera sends boxes of its
  own (XM's AI push, majestic's feed, ONVIF metadata, Dahua's IVS), those
  feed the same tracker for a camera the recorder is not looking at: one
  box at a time, so nothing tells a track missed; it goes by time only
  (15 s). This is for a board without the recorder's detection: the
  pages offer Loitering only where the recorder has a person or vehicle
  model (and then look at the camera themselves), so there `rec_loiter`
  is written to the file or over the API.
- **Cost.** No engine time of its own (the looks it needs are the
  people's); per camera with it on, 16 tracks of 48 bytes allocated while
  it is on, a few microseconds a look.
- **Tests:** `test_core`'s `test_loiter_tracker` (a person walking in and
  staying, misses and the lost time, a camera's boxes lost by time, out
  of the area, a class not watched, a step out and a long one out, two
  people side by side, a one-look false find, the settings' parsing) and
  `test_loiter_hub` (the rule switches a camera on; a stay is its event);
  `test_ui` (the row, its editor, saved).

## Faces

Where the board has OpenIPC/nvtnpu-models' face detector (YuNet,
`yunet-160x160.nvtm`, found as every model is: [Models](#models)), Face is
a fourth kind: a second stage on the people a look finds. A model copied in
while vigild runs is taken within a few seconds (the engine's abilities are
asked again every 5 s); a file there that is not an NVTM v1 face model, or
larger than its arena can account for, is refused without being read whole.
Plate models downloads it like a plate set (its Face models table, below
the sets): from the newest release that has it, else from master's files
(no release so far, v1 to v3, has it; see [Models](#models)); Recorder
events says where it can be downloaded once GitHub was checked, or that
neither a release nor master has it yet.

- **What it looks at:** the top of each person's box, a square as wide as
  the person (at least a third and at most all of its height), from a
  twentieth of that above the box (`yunet_head_crop`, the square the model
  was calibrated and checked on), scaled to 160x160. The biggest persons
  first, four a look at most; a person shorter than 48 pixels of the
  decoded picture is left out (its face would be a few pixels). A square
  under the scaler's least window (64 pixels on Novatek) is that least,
  about the same centre: the faces are mapped back through the window
  cut.
- **Face needs Person looked for.** A camera with Face on is looked at for
  people whatever its Person switch says; with Person off, the people are
  not reported, only their faces. Switching Face on for a camera that does
  not look makes it look (at `normal`), as any kind does.
- **How sure:** the face network's own score, apart from the person's:
  `rec_sensitivity` `low` 75, `normal` 60, `high` 50 (nvtnpu-models checks
  the int8 build against FP32 at 0.6).
- **The event** is the camera's `face` (origin `recorder`, detail
  "face 88%"), recorded, searched and shown as a camera's, and goes to
  `rec_face`'s rule.
- **Its pictures:** the frame the detector looked at (640x384) and the
  face's crop (160x160), kept in the event images as a camera's AI
  pictures are (kind `face`, the face's box in the frame, detector
  `recorder`; [recording.md](recording.md), "Event images"): one face a
  camera every 5 s at most, the best of its look.
- **Its cost** is in the look's (the engine's load counts it): about 1.6 ms
  of CNN a person on an NT98332, plus NUE2 and the scaler; only while
  there are people in view. The settings' plan counts every look of a
  Face camera as if it had people in it (`face_us`, measured as it runs).

The whole-frame model (`yunet-320x192.nvtm`) is not run. A face large
enough to be worth an event image belongs to a person the detector finds
on the same picture, and the second stage costs engine time only for the
people there are, where the whole frame would cost 3.6 ms on every look of
every camera with Face on, on an engine the cameras already share.

`src/core/yunet.c` decodes the network's twelve int16 maps (per stride 8,
16, 32: the face and objectness logits, the box, five landmarks; each
tensor's scale from the model file's table) and runs NMS (0.3), as
nvtnpu-models' reference decode (`scripts/yunet_eval.py`) does; the unit
tests check it against that decode on the model's real outputs.

## Face search

Faces found again by likeness (AI > Face search; `src/core/face_emb.c`,
`POST /api/v1/ai/faces/search`). Where the platform has a
face-recognition network (`hal_det_face_embed`; `hal_det_caps_t.face_embed`),
each face the recorder keeps (one per camera per event hold, the one
whose frame and crop go to the event images) is also given to it: the
face aligned on YuNet's five landmarks to ArcFace's 112 x 112 template
(`face_align_fit`, a least-squares similarity), its 128 numbers
L2-normalised and rounded to int8 (cosine within 0.01 of the float's),
and kept beside the recordings (`vigil-faces/YYYYMMDD.emb`, 144 bytes a
face, 64 MiB or 400 days: [recording.md](recording.md#face-likeness)).
A search is a dot product of 128 bytes per face kept, int8 into 32-bit
sums (what NEON's and SSE's integer multiply-adds do a vector at a time):
a year of a busy recorder (100 000 faces) is 14 MB read and 13 million
multiply-adds (not measured on a board). Two faces are counted one person from a cosine of 0.363
(OpenCV's for SFace), the results newest first with how alike.

The model is OpenCV Zoo's **SFace** (`face_recognition_sface_2021dec`,
Apache-2.0: a MobileNet with PReLUs and a 128-wide head), compiled for the
NT9856x/NT98332 CNN by nvtnpu-models' compiler (`sface-112.nvtm`: 21.6 MB,
a 22.2 MiB arena; its int8 embeddings within cosine 0.98 of float, pairs
told apart as float does in the compiler's simulator), where vigild looks
for models (`MODELS_FACE_EMB`; downloadable as the face detector is,
[Face models](#face-models)). On Novatek NA51103 it runs
([platforms/novatek.md](platforms/novatek.md#face-search)): measured on
an NT98332, six aligned faces of nvtnpu-models' evaluation set gave
embeddings within cosine 0.989 to 0.997 of the FP32 network's (mean
0.993), 17.2 to 17.8 ms a face. The face is aligned from its 160 x 160
head crop, the scaler's cut of the decoded picture at its full size (the
picture itself is the decoder's again by the time the face is kept): the
template's similarity inverted, each pixel sampled bilinearly, 4:2:0
video range to R, G, B, each byte less 128; the output's scale from the
model's tensor table. Its arena comes out of detection's room only where
it fits beside the channels looked at; otherwise Recorder events says how
much more it needs (and, on an NVR, which Mode has it). The generic
platform's fake engine (`VIGIL_FAKE_DETECT=...embed`) makes up a likeness
per channel for the tests. A picture given to search (`POST /api/v1/ai/faces/search` with a
JPEG) is decoded by the CPU (at most 1280 pixels a side) and handed over
as pixels (`hal_det_face_embed_pic`); on Novatek NA51103 the CPU scales it
into YuNet's 160x160 input (letterboxed), the largest face found is found
again on a square three times its size for its landmarks, aligned on them
from the picture itself and run through SFace, as a look's face is.

**Tests:** `test_core`'s `test_face_emb` (the int8 cosine against the
float's, a record and its CRC, the alignment's fit, kept and searched
newest first by camera and time, a torn tail); `test_ui` (the page with
and without a model).

## What fits: the Mode's trade

On an NVR whose decoders and analytics share one video memory, laid out
once a boot (Novatek's HDAL memory: 674 MiB on an NT98332), the Mode
(Operation > Mode, [ui.md](ui.md#settings-screens)) trades channels, the
largest camera picture decoded and the local display for analytics.
`src/core/nvr_budget.c` works each row out from the board's own figures
(`hal_mem_budget`, `hal_mode.h`), never a table of modes:

- every layout's pools: the common pool, OSD, the decoders' scratch, the
  user pool's base (46 MiB on an NT98332);
- the display: the UI plane (8 MiB) and the zero channel's encoder
  (12.5 MiB) unless there is no local display; the video plane's frames
  (40 MiB) in the live view only;
- the live view's decoders: one per channel at its sub-stream (costed at
  D1, `HAL_SUB_W`: a tile of a quarter of the screen or less shows it,
  and a split of them all is the worst), and two main streams at the
  largest size (a full-screen tile and a playback). A decoder's figure at
  a size is the board's measurement (`hal_mem_point_t`, interpolated by
  pixels): on an NT98332 3.0 MiB at D1, 13.8 at 1080p, 24.5 at 4MP, 53.9
  at 4K, 78 at 12MP ([platforms/novatek.md](platforms/novatek.md#video-memory));
- what is left is the analytics'. Each kind needs, besides the others':
  detection its network's arena (yolov8n: 7.4 MiB, read from the .nvtm's
  header where the file is there), its scaled picture and motion map, and
  one channel analysed (its own decoder of the sub-stream: a bitstream
  block and three pictures); plates the set's networks (lpr-world-v2:
  12.8 MiB), a vehicle's picture and the keyframe decoder at the largest
  size; faces YuNet's arena (1 MiB) and its crops; face search SFace's
  (22.2 MiB) on top of faces'; loitering nothing more (it tracks the
  looks' boxes).

A kind that does not fit is greyed with what it needs and what is left;
with every kind that fits counted, the rest is the channels detection
can look at, each looked at every n x the look's time (15.3 ms for
yolov8n) with all n on. On an NT98332 at 36 channels: 8MP live view
leaves 321 MiB to the analytics, every kind fits and every channel is
analysed; menus only 604 MiB; no display 628 MiB. A smaller picture frees
two main streams' worth (8MP to 4MP: 61 MiB).

The platform lays its pools out for exactly that at start
(`hal_run_mode_t`: `max_w`, `max_h`, `display`), the decoders' with an
eighth to spare for sub-streams larger than D1, and gives the user pool
all the rest. A camera whose main stream is larger than the size chosen
still records it; it shows its sub-stream, and plates are not read from
its keyframes. Recorder events shows the memory set aside and what each
kind holds (`hal_det_caps_t.mem_kb`, `mem_used_kb`), and greys a kind the
mode in force has no room for with the nearest mode that has: a smaller
picture first, then a display that decodes less, then fewer channels.
DVRs are not traded: their rows keep every analog input at every class
the chip takes ([architecture.md](architecture.md#mode-and-capabilities)).

**The model is shared.** The table, the decoder cost and the reasons are
`nvr_budget.c`'s. A platform gives only data (`hal_mem_budget`,
`hal_mode.h`):
- the video memory there is;
- every layout's part;
- the planes per local display;
- a decoder's constants (`hal_dec_cost_t`). These are its pictures held
  and their bytes a pixel at its alignment, reduced copies, the bitstream
  buffer (a line, or a step table), a work buffer, output pictures, and a
  buffer the device keeps once;
- the decoders open at once;
- whether only the tiles on screen decode;
- its analytics engine, if any.

The page says when the figures are estimated (`measured` 0) and when the
board has no decoder at all.

| platform | video memory | decoder | figures | analytics |
|---|---|---|---|---|
| novatek | HDAL memory (`/dev/nvtmem0`) | 3 pictures of 25/16 P at 64, reduced copies 3/8 (NA51103), bitstream 9/10 P + 0.4 MiB | measured (`tools/nvt_decmem`) | NPU: detection, plates, faces |
| sigmastar | MMA heap free at `hal_init` | 2 pictures of 1.9 P + 32 KiB at 32, `buf_for`'s steps, 4 outputs at most 1080p, VLC once; only the shown tiles decode; `mi_vdec`'s channels | measured (`tools/sstar_decmem`) | none |
| hi3536dv100, hi3521a, hi3521dv100, fy01 | MMZ (`/proc/media-mem` total) | 7 bytes a pixel (the Mode budget's `mmz_ip_bpp`), base `mmz_base_mb` | estimated | none |
| hi3520dv200 | MMZ (`/proc/media-mem` total) | its memory plan's IP decoder at 1080p as bytes a pixel, 4 at most | measured (the Xiongmai DVR's `/proc/media-mem`) | none |
| rockchip | half the RAM (`MemTotal`) | 6 pictures of 13/8 P at 64, 1 MiB packets; planes: 3 NV12 mosaics, 2 ARGB UI frames | estimated (MPP's sizing) | none (the NPU is not used) |
| intel | half the RAM (`MemTotal`) | 2 + `EXTRA_FRAMES` pictures of 25/16 P at 64, 512 KiB packets; the same planes | estimated (libavcodec's VA-API pool) | none |
| xiongmai | `open_mmz`'s zone (`/proc/umap/mmz`) | 4 DPB slots of 58/32 P at 64 + 4 KiB, a 2 MiB shared bitstream buffer; only the shown tiles decode | measured (`/proc/umap/mmz` on an NBD88X16S-KL-V3) | none (no NPU) |
| generic | `VIGIL_NVR_BUDGET=<MB>` (an NT98332's) or `<MB>:sigmastar[:<decoders>]` | the tests' | | the fake engine's |

Menus only decodes no tile on every platform: the core decides it
(`channels_set_no_tiles`), not each HAL. No local display stops the UI
and the zero channel in the core too. Novatek and SigmaStar also leave
the display device off.

A recorder without an analytics engine whose decoders share a media
memory of a known size (SigmaStar's SSR621Q: its MMA heap) has the same
table without the kinds. The page says once that there is no analytics
engine. Each row shows the video memory its decoders take, and a row
that does not fit says why: the memory, or a decoder that takes fewer
channels than a split of them all (`max_decoders`). There only the tiles
on screen are decoded (`shown_only`), so the live view needs the grid
with one main stream decoded beside it (a still, a thumbnail) or the
main streams alone (full screen and a playback), whichever is larger,
not all of them; a row where the latter is larger says so, since rows
of different channels can then show the same figure
([platforms/sigmastar.md](platforms/sigmastar.md#video-memory-the-modes-table)).

**Tests:** `test_mode`'s `test_nvr_budget` (the classes, the counts, the
interpolation, rows on a board with an NT98332's figures, each display,
the suggestions) and `test_nvr_sigmastar` (an SSR621Q's: no engine, the
grid with a still or the main streams alone, the row's note, every
resolution's rows growing with their channels, the decoder's channels); `api_test.py` and
`webui_test.py` on the generic platform's `VIGIL_NVR_BUDGET`
(`<MB>:sigmastar[:<decoders>]` for an SSR621Q's figures); `test_ui`
(`operation_mode_nvr_*`, `operation_mode_nvr_sigmastar*`).

## The engine's load

A look costs engine time (`hal_det_caps_t.look_us`, measured as it runs), and
there is one second of engine time a second. The page and
`GET /api/v1/ai/recorder` show:

- the engine's use over the last seconds, measured from the platform's busy
  time;
- what the settings ask for: each camera's looks a second times a look's cost
  (a camera read for plates, its plate stage as well, `look_us[HAL_DET_PLATE]`,
  `plate_us` in the API: once a second at most, from its main stream's
  keyframes; in every look where the looks are of the main stream itself).
  at their most (the motion gate makes it less while nothing moves);
- room left: how many more cameras at `normal` fit.

Operation > Status shows the same use under Decoders; the web's Status page
shows it on its Decoders tile.

## The motion gate

A look costs the shared engine whether or not anything happens in front of
the camera, and most of the time nothing does. So before each look a gate
(`src/core/detgate.h`) asks whether the picture is worth it. What says
something moves, for each camera, in this order:

1. **The camera's own alarms:** its motion, or a person, vehicle, ... it
   recognised itself (NETIP alarms, Dahua events, Hikvision's alert stream,
   ONVIF events). They count once the camera has sent a motion alarm, and
   while its last one is at most 10 minutes old (a camera that sends only
   what it recognised, a person, a line crossed, a plate, says nothing of
   what it does not look for: the measure decides for it, and its
   recognitions are looked at too); when its event connection is lost
   (it reconnects, the subscription goes) they count again only from its
   next motion alarm. While it reports, and 3 s after (an XM camera's motion
   alarm is a pulse: its stop comes a fraction of a second after its
   start), its pictures are looked at; otherwise they are skipped before
   anything is asked of the platform.
2. **The platform's motion measure** on the picture already scaled for the
   network, against the camera's last picture measured: on the Novatek
   NA51103 and NA51068 the DEI engine (their deinterlacer, idle on an NVR
   and on a DVR's network cameras; under a millisecond a picture and
   microseconds of the CPU, see [novatek.md](platforms/novatek.md)), a
   block of its map that moves much of the time (a clock in the picture,
   a blinking light) learned as the scene's and not counted
   (`src/platform/motion/mblock.h`); where the DEI is not there (no
   module, no room, a failure), the CPU against a learned background
   (`src/platform/motion/mgate.h`), where that costs under a third of a
   look. A still picture is skipped. Other platforms have no measure yet.
   Where the DEI is there, it measures every picture looked at, whatever
   let it through (the camera's alarms too), for the AI Heatmap's motion
   (its moved blocks, the habitual ones left out:
   [recording.md](recording.md#detection-boxes-and-activity-grids)); the
   gate is told only of the measures it asked for.
3. **Neither:** every picture is looked at.

Whatever says so:

- **a forced cycle:** when the last look is 3 s old, the next 2 pictures
  are looked at whatever their motion, so a person standing still, or a
  camera whose alarm was missed, is seen again. On an NT98321 five
  pictures a cycle found little more than two: of 211 cycles, the 2nd to
  5th found something where the 1st had found nothing in 9 (4 %), the
  later pictures repeating the first's still view;
- **activity:** a look that finds something new or moved (a box overlapping
  none of the last look's by half) keeps the cycle going. A parked car,
  found in the same place each time, is not activity.
- **plates:** a look that first sees a vehicle to read has the next 2
  pictures looked at too, still or not: a car
  that pulls up and stops is read from the look that sees it again, not
  at the next forced cycle. A parked car is seen at the forced cycles
  only, and keeps its track between them (the reader keeps a track 5 s),
  so its re-checks back off as before rather than starting again each
  cycle.

A skipped picture spends the camera's turn but adds no engine time, so the
engine's use (the bar on Recorder events) is what was really run.
`GET /api/v1/ai/recorder` has the gate's counts since each camera's gate was
made: `"gate"` (every camera's pictures and skips, and the measure: which,
how many pictures, what one took), and each channel's `"gate"` (what
decides now, the camera's alarm, its pictures, skips, looks by why, and
the looks that found activity). Once a minute the log has the same for the
last minute, a line a camera.

## Platforms

`src/hal/hal_detect.h` is the contract. A platform without an engine links
`src/platform/hal_detect_none.c`, and Recorder events says the board has none.
The generic platform's `hal_detect_fake.c` pretends to have one when
`VIGIL_FAKE_DETECT` is set (tests, a PC).

| Platform | Engine | Network | A look | Verified |
|---|---|---|---|---|
| Novatek NA51103 (NT98331, NT98332) | CNN (+ NUE2 for the picture) | OpenIPC/nvtnpu-models `yolov8n.nvtm`, 640x384, 8 classes | 15.4 ms (CNN), 0.53 ms (NUE2) | NT98332: people found on two cameras, events and rules |
| | | faces: `yunet-160x160.nvtm`, 160x160, on each person's top | 1.6 ms (CNN) a person | NT98332: the reference decode's faces on nvtnpu-models' crops, the stage on live cameras |
| Novatek NA51103: plates | CNN (the vehicle cropped on a videoproc from a main-stream keyframe) | OpenIPC/nvtnpu-models `lpr-spotter-v13b`, `lpr-world-v2` (STN, recognizer) | 193-233 ms a read on a car filling a 4K picture, the crop of a 3510x2160 window included (NT98566: 6 ms spotter, 0.1 ms STN, 10.6 ms recognizer) | NT98332: a known plate read end to end, the car found on the sub-stream and read from a requested 4K keyframe, injected over the camera's pictures, in 0.41-0.69 s; two 4K plate cameras at once ([novatek.md](platforms/novatek.md#plates)); no live car yet |
| Novatek NA51068 (NT98321, NT98323) | CNN (+ NUE2 for the picture) | the same `yolov8n.nvtm` | 33 ms a look on a busy DVR: CNN 22 ms (15.9 ms idle), scaler 6, NUE2 1.2, decode 2.7 | NT98321: seven cameras looked at (an analog one, six network ones), people and cars reported as events on five of them, the analog one among them ([novatek.md](platforms/novatek.md#na51068-an-ahb8008r-lme-nvt)) |
| | | faces: the same `yunet-160x160.nvtm` | 10.8-11.6 ms a look's face stage | NT98321: the stage on live cameras, face events and `rec_face`'s rule on two (not checked against the pictures) |

Novatek's details (the decoders, the scaler, NUE2, the memory) are in
[platforms/novatek.md](platforms/novatek.md#recorder-detection).

## Licence plates

Where the platform also has the plate models (`HAL_DET_PLATE` in its
kinds), a camera whose Plate read switch is on (its `rec_plate` rule in
force, enabled: the fourth kind beside Person, Vehicle and Animal) has its
vehicles' plates read. A camera from a file before the switches is never
given plates by itself.

- **What it looks at:** the vehicles are found on the **sub-stream**, as on
  every camera (the looks cost what any camera's do), and tracked there (a
  ByteTrack tracker, so a vehicle keeps its id while it moves), in the main
  stream's pixels. The plate is read from the **main** stream, for its
  detail (a plate is some 20 pixels wide on a 640x360 sub-stream, too few
  to read), but only from single keyframes, not by decoding it all the time.
- **A read:** when a look has a vehicle due a read (not read yet; read once
  and not yet confirmed; moved since), the camera is asked for a keyframe of
  its main stream at once (`channels_want_keyframe`: NETIP's
  `OPForceIframe`, RTCP or ONVIF `SetSynchronizationPoint`, Dahua's and
  Hikvision's own; [architecture.md](architecture.md), keyframe requests),
  and the next keyframe that comes, asked for or the camera's own, is taken
  through a keyframes-only tap and decoded alone: a keyframe needs no other
  picture. A camera that does not answer gives its next keyframe of the GOP;
  a wait is given up after 4 s and started again by the next look that
  still has a vehicle due.
- **A parked car's re-check asks nothing:** a vehicle read before and
  re-checked while it stands still (the re-checks back off from 10 s to 5
  min) is due again, but its reads take the camera's own next keyframe
  (waited for up to 10 s, a GOP) instead of asking for one each: those
  asks were IDRs every client of the camera paid for, up to 20 in two
  minutes for a few parked cars. The keyframe decoder is not kept open
  for such a wait. A new vehicle, or the parked one moving, asks at once,
  a quiet wait going on included.
- **The keyframe decoder** is kept 30 s after a read (it was 3 s, and was
  opened again for nearly every read of a car that stood a while: 11
  times in one run on an NT98321); its memory is set aside for it either
  way, so only its decoder channel is held longer. It is opened again for
  another camera's size or codec; each opening is logged with why.
- **Asked for ahead:** a vehicle's track is confirmed on its second look,
  and only then is it due. So the look that first sees a vehicle (a sure
  box, wide enough to read, no track yet) already asks for the keyframe,
  which is kept until the look that has the vehicle due and read then; a
  camera answers in some 200 ms, about a look's interval, so the read no
  longer waits for the keyframe after the vehicle is due. One asked for
  ahead and not read within 1 s (the box never made a track) is dropped,
  and no keyframe is asked for ahead for 10 s after that: an IDR the
  camera sends for nothing costs its recording some bitrate. The vehicles' boxes of the last look, moved on
  to the keyframe's time at their tracks' speed, choose where to read: the
  least read first, up to two vehicles a keyframe. The platform crops each
  from that full-resolution picture, with room around it, to 832x512 (the
  picture is never scaled whole), and three networks read it: a spotter
  that finds the plates on it (416x256), a spatial transformer that
  straightens one (130x70 in, a thin-plate spline out) and a recognizer
  (128x64) whose output an attention decoder on the CPU turns into text. Up
  to three of the plates the spotter found are read, until one is sure
  enough.
- **How often:** a keyframe a second at most a camera, so a vehicle that
  stays is read again about a second later and its reads can agree; one
  confirmed is not read again unless it moves. The keyframes' decoder is
  the platform's one for all cameras, opened at the stream's size for the
  first keyframe and given back 3 s after the last, so its picture's
  memory (14 MB at 3840x2160) is held only while plates are being read.
  `GET /api/v1/ai/recorder` counts each camera's keyframes read, waits
  given up, those asked for ahead and never read, and the wait for one
  (`plate_keys`, `plate_keys_missed`, `plate_keys_unused`,
  `plate_key_wait_ms`).
- **A camera without a sub-stream** is looked at on its main stream, and
  its looks read the plates in their own pictures (a decoder at the main
  stream's size all the time: turn plates on for the cameras that face a
  gate or a road, not every one).
- **When a plate is reported:** a vehicle's reads are voted. Two agreeing
  reads that are sure enough (each 50 % on the whole and 60 % on its least sure
  glyph), or one read at 90 %, confirm its plate; a vehicle's reads are also
  combined glyph by glyph, and an unsure read a glyph or two from a plate this
  recorder confirmed before is taken as that plate. Once confirmed, a vehicle
  is not read again unless it moves; one standing still is read again ever
  more seldom, in case another car took its place. A vehicle that leaves
  without a confirmed plate is reported once with its best read, marked
  unconfirmed.
- **What is reported:** the plate goes to the plate hub (`plate.h`) with
  origin `recorder` and its country where the model tells it (`lpr-world-v2`
  has a country head): one event per plate, recorded, searched and shown as a
  camera's plates are, and to the `rec_plate` rule (Plate read (recorder)) as
  well as Listed plate's. An unconfirmed read is kept and shown, marked, and
  raises no alarm.

The reader is SoC-neutral (`src/platform/lpr/`: the arithmetic between the
networks, the votes, the tracker, the models' manifests) and tested on the
host against the reference pipeline's numbers (`tests/test_lpr.c`). A
platform brings the three networks (`LprBackend`, `lpr_run.h`) and the
vehicle's picture.

## The network

YOLOv8n, exported without its decode head. `src/core/yolo.c` decodes its six
int16 maps (DFL boxes, class logits) and runs per-class NMS in the core, so
it is tested on the host. On an NT98332's real outputs it gives the same
detections as nvtnpu-models' own decode, to 0.1 px. The classes map to the
events this way:

- person: `human`;
- bicycle, car, motorcycle, bus, truck: `vehicle`;
- cat, dog: `animal`.

The event's detail keeps the class and its score ("car 59%").

## Models

The networks are files beside vigild, not part of it, and the plate sets do
not fit a 16 MB NOR flash image at all. `src/core/models.c` looks for a
model by its file name in this order (`models_path`):

1. `models.path`, a directory of your own, such as a mounted NFS share;
2. `vigil-models` beside the recordings on each recording disk (as
   `vigil-images`): every recording target whose pool is mounted, in
   `record_targets`' order (one directory per disk), a disk whose pool is
   another recorder's included: it is played back, so it is looked in;
3. the firmware's own, `/usr/share/vigil/models` (`VIGIL_MODELS` in the
   environment overrides it).

A loader that needs several files of one set finds the set's manifest with
`models_path` and reads the rest from the same directory.

### Licence-plate model sets

OpenIPC/nvtnpu-models publishes the plate networks as sets, in its
releases:

| Set | Release | Files | Size | Plates |
|---|---|---|---|---|
| `lpr-world-v2` | v3 | `lpr-world-v2.json` (the manifest: files, alphabet, countries, plate formats), `lpr-spotter-v13b.nvtm` (+ `.json`), `lpr-world-v2-stn.nvtm` + `-stn_head.bin`, `lpr-world-v2-rec.nvtm` + `-dec.bin`, `-region.bin` (the country head) | 11 MB | Russian and Soviet-era, Dutch, German, Belgian, French, Polish, Spanish, Italian, Chinese |
| `lpr` (fixed names) | v2 | `lpr_spotter.nvtm` (+ `.json`), `lpr_stn.nvtm` + `lpr_stn_head.bin`, `lpr_rec.nvtm` + `lpr_dec.bin`, `lpr_recognizer.json` | 7 MB | Russian |

`models.plates` names the set the recorder reads plates with: a named set
by its manifest's name, the fixed-names set as `lpr` (majestic reads those
names where there is no manifest).

Events > Recorder events, Plate models (and the web interface's same
section) lists the sets installed in every directory looked in, which one
is in use, and the sets in the repository's releases (GitHub's API: each
asset's size and sha256, and the set manifests among them, each read only
when its bytes are the release's sha256; a set with a
file whose sha256 neither the release nor its manifest gives is not
offered). Download fetches the chosen set into `models.path`, or the
`vigil-models` of the first disk recorded onto (made then: looking at the
page makes nothing). Never onto a disk that is another recorder's
(read-only until taken over: "the recording disk is another recorder's
(read-only): take it over, or set a models directory of your own") or a
read-only target's:

- a file already there is kept when its bytes hash to the release's
  sha256 (Again fetches a file damaged since, at its size or not);
- each other file into `.<name>.part`, continued (`curl -C -`) when a
  download stopped half way is started again;
- each file's size and sha256 checked against the release's;
- once all are checked, renamed into place together, the manifest last: a
  loader never sees a set half there. A set downloaded again has its
  manifest withdrawn just before its new files go in, and back (the new
  one, or the same) last;
- what vigild writes in the directory (a `.part`, the index) is opened
  without following links, curl writing into the `.part` vigild opened: a
  share others write too cannot point vigild's writes at another file.
  The catalogue's documents and curl's logs go to a private directory in
  `/tmp`;
- refused before anything is fetched when the disk has no room for what is
  still to come;
- recorded in `vigil-models.json` in that directory (each file's size,
  sha256 and release), so the page can say whether an installed set is the
  release's;
- the set becomes `models.plates` when asked to, or when none was chosen.

#### What no release has yet: master's files

A model merged into nvtnpu-models before a release was made (YuNet, at
v3) is looked for on master too, after the releases: master's tree
(GitHub's `/git/trees/master?recursive=1`, one more document) is taken as a
release of its own, tag `master`, its files read from
`raw.githubusercontent.com`. The compiler's, the scripts', the workflows'
and the licences' files are not candidates. A file's sha256 comes from
master's `SHA256SUMS` where there is one, else from the model's manifest
(`<name>.json`'s `"model": {"files": {name: sha256}}`, or `manifests.json`
where a model's `files` is such an object); a file with neither is not
offered. Such an offer is marked "from master (unreleased)" (`master*` in
the sets' table, "master (unreleased)" in the face models'), and a plate
set from master is offered only when no release has one of its name. A
master tree that cannot be read leaves the releases' catalogue as it is
(the log says why). Today master holds the models' sources and build
scripts but not their compiled `.nvtm` (those are the releases' and the
CI's): until it does, or a release has them, the face models show "not
published yet".

#### Face models

The face detector (`yunet-160x160.nvtm`, Face) and the face recognizer
(`sface-112.nvtm`, Face search) are offered as files of their own, each
with its manifest `<name>.json` where it has a sha256 of its own (the
network is what is loaded: a manifest only master's tree vouches for is
left out). They download as a set does (the checks, the `.part`, the
index), never become `models.plates`, and are used wherever they are found
(`models_path`). Remove deletes the manifest, then the network.

Remove deletes a set from the directory downloads go to, its manifest
first, its files only where no other set there names them; the firmware's
own cannot be removed, and a removal confirmed for a directory downloads
no longer go to (models.path changed meanwhile) is refused. A download
and a removal do not run at once.
