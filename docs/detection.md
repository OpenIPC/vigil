# Recorder detection

On a board with a neural-network engine, the recorder looks at the cameras
itself and reports people, vehicles and animals as if the camera had said so.
This is for cameras that detect nothing on their own, or detect it badly. The
settings are on **Alarm > Recorder events** ([ui.md](ui.md#alarm)), the web's
page of the same name, and per camera in the configuration
(`cameras[].rec_detect`, `rec_sensitivity`; [api.md](api.md)).

## What happens

- **Per camera, how often it looks** (`rec_detect`):
  - `low`: once a second;
  - `normal`: 4 times a second;
  - `high`: 8 times a second;
  - `motion`: 4 times a second while the camera reports motion, and not at all otherwise;
  - `off`: never (the default).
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
  sources, `rec_human`, `rec_vehicle` and `rec_animal` (`rec_plate` is
  reserved for plates read by the recorder). So Recorder events' rules arm and
  act independently of Camera events'.

## The engine's load

A look costs engine time (`hal_det_caps_t.look_us`, measured as it runs), and
there is one second of engine time a second. The page and
`GET /api/v1/ai/recorder` show:

- the engine's use over the last seconds, measured from the platform's busy
  time;
- what the settings ask for: each camera's looks a second times a look's cost.
  `motion` cameras count as a range, from none to their most;
- room left: how many more cameras at `normal` fit.

Operation > Status shows the same use under Decoders; the web's Status page
shows it on its Decoders tile.

## Platforms

`src/hal/hal_detect.h` is the contract. A platform without an engine links
`src/platform/hal_detect_none.c`, and Recorder events says the board has none.
The generic platform's `hal_detect_fake.c` pretends to have one when
`VIGIL_FAKE_DETECT` is set (tests, a PC).

| Platform | Engine | Network | A look | Verified |
|---|---|---|---|---|
| Novatek NA51103 (NT98331, NT98332) | CNN (+ NUE2 for the picture) | OpenIPC/nvtnpu-models `yolov8n.nvtm`, 640x384, 8 classes | 15.4 ms (CNN), 0.53 ms (NUE2) | NT98332: people found on two cameras, events and rules |

Novatek's details (the decoders, the scaler, NUE2, the memory) are in
[platforms/novatek.md](platforms/novatek.md#recorder-detection).

## The network

YOLOv8n, exported without its decode head. `src/core/yolo.c` decodes its six
int16 maps (DFL boxes, class logits) and runs per-class NMS in the core, so
it is tested on the host. On an NT98332's real outputs it gives the same
detections as nvtnpu-models' own decode, to 0.1 px. The classes map to the
events this way:

- person: `human`;
- bicycle, car, motorcycle, bus, truck: `vehicle`;
- cat, dog: `animal`.
