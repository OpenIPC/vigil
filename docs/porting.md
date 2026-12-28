# Adding a platform

This guide shows how to bring vigil to a new SoC family, using SigmaStar
as the running example. A port touches only `src/platform/<name>/`,
`cmake/platforms/<name>.cmake` and, if the board needs set-up, a script
under `scripts/<name>/`. The core, the sources and the UI stay as they
are. If a port seems to need a change there, the HAL is missing something:
change the HAL header for every platform instead of adding an `#ifdef`.

Read [architecture.md](architecture.md) first for the terms used here.

The SigmaStar port now exists for infinity2m
([platforms/sigmastar.md](platforms/sigmastar.md),
`src/platform/sigmastar/`). The steps below are the general recipe; where
they differ from it (it takes the headers and shared libraries as the
firmware ships them, not an SDK root, and binds the decoder straight to the
display), the finished port is the reference.

### Another SoC of a family vigil already has

A SoC whose vendor API is one vigil already drives is not a new HAL. Its
differences go into the shared code instead of a copy of it. hi3521a is the
example: its MPP is hi3536dv100's (VO layers, private decoder pools, VPSS
group crops), so both use `src/platform/hisilicon/common/hal_hi_mpp.c`.
Each has a `hi_soc.h` on its include path: the name, the channels, the
decoder's codecs and limits, the VO interfaces, the cursor layer, and
`HI_CAPTURE` for analog inputs (`hi_cap.h`, implemented in the SoC's own
directory). Whatever only the new SoC needs is compiled in only where its
`hi_soc.h` asks for it, so the older SoC builds exactly as before. Check
that by building it before and after and comparing the platform objects
(`objcopy --strip-debug`, then `objdump -s`): for hi3521a they were
byte-identical on hi3536dv100 and hi3520dv200.

The analog front end's glue (chips found, set up for a plan, signal,
coax, picture) is SoC-neutral in `src/platform/afe/afe_host.c`. A SoC adds its own
capture unit (VI), its pools and its Mode budget (`hi3521a_plan.c`,
plain numbers with a host test, as `hi_dvr_plan.c` is for hi3520dv200).

hi3521dv100 is the third on `hal_hi_mpp.c`: its SDK's MPP headers are
hi3536dv100's but for `hi_defines.h`, so the NVR side needed only a
`hi_soc.h` and the SoC added to `hi_display.c`'s HDMI and VO conditions.
Its capture pipeline follows `hi3521a_pipe.c` with what the SDK's samples
do differently (VI's byte masks, the channels' binding, the encoder's GOP
attributes). The libraries' C library is a second axis, independent of
the MPP generation: hi3521dv100's are glibc-built on a musl image, so its
link line is hi3520dv200's (glibc-compat), not hi3536dv100's.

## 1. Start from the generic platform

`src/platform/generic/hal_generic.c` implements every HAL function as
"not available". Copy it to `src/platform/sigmastar/hal_sigmastar.c` and
add `cmake/platforms/sigmastar.cmake`:

```cmake
# SigmaStar SSD20x / SSC33x: …  Vendor SDK: give its root with
# -DSIGMASTAR_SDK=… (never a default path).
set(SIGMASTAR_SDK "$ENV{SIGMASTAR_SDK}" CACHE PATH "SigmaStar SDK root")
if(NOT EXISTS "${SIGMASTAR_SDK}/include/mi_sys.h")
  message(FATAL_ERROR "set SIGMASTAR_SDK to the SDK root; now '${SIGMASTAR_SDK}'")
endif()

set(VIGIL_HAS_UI OFF)                 # ON once hal_ui is implemented
set(_ss ${CMAKE_SOURCE_DIR}/src/platform/sigmastar)
set(VIGIL_PLATFORM_SOURCES ${_ss}/hal_sigmastar.c)
set(VIGIL_PLATFORM_INCLUDES ${SIGMASTAR_SDK}/include ${_ss})
set(VIGIL_PLATFORM_LIBS -L${SIGMASTAR_SDK}/lib mi_sys mi_vdec mi_disp)
```

Add the name to the `STRINGS` list in `CMakeLists.txt`, then configure and
build:

```sh
cmake -B build-ss --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-linux-gnueabihf- \
      -DVIGIL_PLATFORM=sigmastar -DSIGMASTAR_SDK=<sdk>
cmake --build build-ss
```

The version is the date of the last commit with its hash, `26.12.27
(a7c83da)`, asked of git when CMake configures. A build whose sources have no
`.git` passes them (`-DVIGIL_DATE=26.12.27 -DVIGIL_HASH=a7c83da`), or gets the
date of its files and no hash (`cmake/version.cmake`).

At this point `vigild` already ingests and records cameras on the board,
because recording never depends on the HAL. That is the first check: run
it with `-c rtsp://…` and play back a segment.

The variables a platform file sets:

| Variable | Meaning |
|---|---|
| `VIGIL_PLATFORM_SOURCES` | The platform's `.c` files |
| `VIGIL_PLATFORM_INCLUDES` | Include paths (SDK headers, the platform directory) |
| `VIGIL_PLATFORM_DEFS` | Compile definitions, for code shared by several SoCs of one vendor |
| `VIGIL_PLATFORM_LIBS` | What to link: SDK libraries, linker flags |
| `VIGIL_HAS_UI` | `ON` builds the LVGL UI and requires `hal_ui.h` |
| `VIGIL_UI_COLOR_DEPTH` | 32 (ARGB8888) or 16 (RGB565), whatever the UI layer takes |
| `vigil_platform_extras()` | Optional function that adds extra tools (e.g. `fbtest`) |

## 2. Capabilities: `hal.h`

`hal_caps()` returns a static `hal_caps_t`. Set only what works. The core
decodes only when `.decoder` is set and runs at most `.max_channels`
channels; the UI labels the board "DVR" when `.capture` is set:

```c
static const hal_caps_t g_caps = {
    .name = "sigmastar", .display = 1, .decoder = 1,
    .dec_max_w = 2560, .dec_max_h = 1920,  /* hal_dec_open refuses larger */
    .max_channels = 4,
};
```

`.max_channels` also decides the UI's layouts (2x2 up to 4 channels, 3x3
from 5, 4x4 from 10). Set `.fixed_tiles` when the platform places the
tiles itself and `hal_display_set_tile` cannot move them: the UI then
offers only the 2x2 view.

`.mode` points at the platform's budgets for the recorder's Mode
(`hal_mode.h`, [architecture.md](architecture.md#mode-and-capabilities)):
an NVR sets its channels (`ip_max`, `channels_max`); a DVR board its analog
inputs and their formats, the encoder's and decoder's pixels a second, the
media memory (`mmz_kb`: what a mode allocates, worked out from what the
platform's drivers take for it, measured on the board; or a base and bytes
per pixel) and whether its split is U-Boot's `osmem` (`split`). Only the modes that ran on a board go into `verified`; the rest
are offered marked "not verified". Without `.mode` the platform is an NVR
of `.max_channels`.

`hal_init(w, h, out)` brings up the vendor media system and the display:
a w×h screen (1280×720), the UI's and the tiles' coordinates, sent out at
mode `out` (`display.output`) if the platform has it, else at its own
mode. An all-zero `out` is `display.output: auto`: the monitor's own mode,
the one `hal_display_preferred()` gives (its EDID's native mode, when the
board drives it), and w×h at 60 Hz without one. A platform that cannot
read the monitor answers -1 there and starts at w×h. If it fails, it must undo what it already
brought up itself: vigild then exits without calling `hal_shutdown()`.
`hal_shutdown()` undoes a successful `hal_init` in reverse order.

## 3. Decoder: `hal_decoder.h`

These functions are called from the channel's own thread, one thread per
channel. Different channels may call them at the same time, so they must
not share unlocked state.

- `hal_dec_open(ch, codec, si)`: create channel `ch`'s decoder for
  `si->width × si->height` with `si->refs` reference frames, or return -1
  if the hardware cannot (too large: the channel is then only recorded).
  Size the
  picture memory from these values instead of the maximum: on small boards
  that is the difference between fitting three cameras or one. When the
  stream changes, the core calls `hal_dec_close` and then opens again; a
  failed open is retried after a few seconds. Connect the decoder's output
  to tile `ch`.
- `hal_dec_send(ch, au)`: one complete Annex-B access unit. Keyframes
  already carry their parameter sets. Wait a bounded time if the decoder is
  full (around 100 ms), then return -1. After a -1, the core sends nothing
  more until the next keyframe. Return -2 when decoding shows the decoder
  can never take this stream (a profile the hardware lacks, found only at
  the first picture): the core closes it and handles it like a failed open
  (`no decoder`, retried after a few seconds).
- `hal_dec_reset(ch)`: called after a reconnect. Drop queued data, keep the
  decoder, and do not leave the old picture on screen.
- `hal_dec_close(ch)`: destroy the decoder and release everything it
  holds.

Pictures must not travel back to the core: bind decoder → scaler →
display inside the platform (on SigmaStar: MI_VDEC → MI_SCL or MI_DIVP →
MI_DISP, linked with MI_SYS_BindChnPort).

## 4. Display: `hal_display.h`

`hal_display_set_tile(ch, r)` puts channel `ch`'s video into rectangle `r`
(screen pixels). `hal_display_set_aspect(ch, w, h, how)` gives the shape to
show the picture at (the camera's display aspect ratio, which for an
anamorphic sub-stream is not its coded size's; 0:0 the decoded picture's
own) and how it fills the tile: `VG_ASPECT_FIT`, placed with `aspect_fit`
(`src/core/aspect.h`), black around it; `VG_ASPECT_STRETCH`, the whole
tile; `VG_ASPECT_FILL`, the whole tile at that shape, the middle of the
picture `aspect_crop` gives (a crop in the decoder's, the scaler's or the
display's path) scaled over it, or, on a platform that cannot crop, fitted.
All on the output's own pixels (`aspect_map` when the output's size differs
from the screen's). Until the first call, the decoded picture's own shape; it comes
from a channel's thread (before `hal_dec_open`, and when the main stream's
SPS arrives) or the main thread (the setting), while tiles move. `set_tile`
is called when a channel starts (the 2x2 tiles of `frontend_tiles()`)
and again, from the main thread while the decoders run, whenever the UI
changes the layout or shows a channel full screen: the tile may move and
grow. `hal_display_clear_tile(ch)` hides the channel until it is placed
again; nothing of its picture may stay on screen, including in parts of
the screen no other tile covers now.

`hal_display_set_zoom(ch, z)` (optional, `hal_caps()->zoom`; 0: a no-op
and the UI offers no zoom) is the UI's digital zoom: tile `ch` shows part
`z` of what it shows at 1x, enlarged over the tile, `z` in `VG_ZOOM_ONE`
units of the tile (NULL: 1x). Keep it as given and turn it into pixels
whenever the tile, the aspect or the decoder changes: `aspect_zoom` takes
the window and the part of the picture at 1x and gives them under the
zoom (a crop in the scaler's or the display's path, and in fit a smaller
window where the zoomed part reaches into the bars). Only what is shown
changes.

`hal_display_modes()` lists the output modes the board can run at,
`hal_display_mode()` the one in force, and `hal_display_set_mode()` switches
while running (the Display page tries a mode before saving it, and puts
the old one back unless the user keeps it). The screen stays w×h: the
platform scales the UI layer and the tiles to the mode (SigmaStar: the
GOP's stretch and a video layer at the output's size). A platform that
cannot switch lists the mode it runs and refuses any other.

The output's adjustments are optional, each announced by a `hal_caps_t`
flag (0: the call returns -1 and the Display page hides the control):
`hal_display_set_margins()` (`margins`) draws everything (tiles, UI layer,
pointer) inside the rectangle `overscan_inner()` leaves of the output,
black around, the screen's coordinates and `hal_display_grab()`'s picture
unchanged; `hal_display_set_picture()` (`picture`) applies a preset's
colour controls (`picture.h`) to HDMI/VGA; and
`hal_audio_set_volume()` (`audio_out`, `hal_audio.h`) sets the HDMI sound's
volume and mute, also before anything plays. With `audio_out` the core
also plays one camera's sound: `hal_audio_open(48000, 2)`, then
`hal_audio_write()` of 16-bit interleaved frames from its audio thread
(block while the output's buffer is full, a frame's time or so),
`hal_audio_close()`; a platform without sound returns -1 from open and
the core says so once.
`hal_display_set_ui_depth(bits)`, called before `hal_init()`, asks for
the UI plane at 32 or 16 bits a pixel (`display.ui_format`); a platform
that offers both sets `hal_caps_t.ui_depth` to the bits in force, which
the Display page shows the choice for, and every other one keeps the
call a no-op and `ui_depth` 0.

## 5. UI: `hal_ui.h`

The UI is an LVGL display on a graphics layer above the video. Two parts:

- `hal_ui_create(w, h)` creates the `lv_display_t` and its flush callback,
  which writes LVGL's rendered areas to the graphics layer. Choose:
  - **Framebuffer** (`/dev/fbN`): LVGL's own `lv_linux_fbdev` driver
    (see `src/platform/hisilicon/common/hal_ui_hifb.c`). Set the pixel
    format before creating the display, and keep any fd that holds the
    mode open: some drivers reset the layer when the last fd closes.
  - **A DRM plane**: render into a buffer and flip it in. Use two buffers,
    or the screen can show a half-drawn frame
    (`src/platform/rockchip/hal_ui_drm.c`).
- `hal_ui_hole(&color, &opa)` says how a tile is left see-through:
  - With per-pixel alpha (ARGB plane, `GOP` with alpha on SigmaStar):
    any colour with `LV_OPA_TRANSP`.
  - With a colour key: the key colour with `LV_OPA_COVER`, and enable the
    key on the layer (hifb uses magenta `0xFF00FF`).

Set `VIGIL_HAS_UI ON` and the right `VIGIL_UI_COLOR_DEPTH` once this
works. The UI runs on the main thread only.

## 6. Capture: `hal_capture.h` (DVR boards)

Only for boards with local video inputs; otherwise leave the stubs. Set
`.capture` in the caps to the number of inputs.

- `hal_cap_start(in, ch, cb, user)`: start input `in`, show it in tile
  `ch` yourself (VI → scaler → display), and encode it. Call
  `cb(user, au)` from a platform thread with each encoded Annex-B AU
  (`au->key` set on keyframes, parameter sets included or sent just before).
- `hal_cap_signal(in)`: 1 while the input sees a video signal.
- `hal_cap_stop(in)`.

Users then add one camera per input, `protocol: capture` with `channel`
N (`-c capture:N` on the command line), N from 0 to `.capture` − 1
(0 … 3 on a four-input board). An input beyond the board's fails to
start and keeps retrying, like an unreachable camera.

## 7. Bring-up scripts

If the board needs kernel modules or libraries, add a script under
`scripts/<vendor>/`. Paths to vendor files come from environment
variables and the script stops with a clear message when one is missing.
No default should point into anyone's home directory. Files staged on a
board go to RAM (`/tmp`) unless the user asks otherwise. See
`scripts/hisilicon/stage_mpp_hi3536dv100.sh`.

## 8. Verify

On the board, with real cameras of the sizes you expect:

1. Every tile shows video, and `vigild`'s status reports the right size
   and fps.
2. The recorded segments decode with
   `ffmpeg -v error -i CAM1_….h265 -f null -`, with no errors printed.
3. Unplug a camera and plug it back: the tile shows the reconnect and
   resumes, and the old picture does not stay up.
4. Watch the vendor's error counters (decoder and display) while it runs.
5. Capture the real output, not only the framebuffer: an HDMI capture
   device, or the display controller's writeback if it has one. This shows
   the video and the UI blended as a viewer sees them.

Finally add `docs/platforms/<name>.md` describing the build, the board
set-up and what was verified, and a CI job if the platform can at least be
compiled on a hosted runner (the Rockchip job in `.github/workflows/ci.yml`
builds its libraries from source on an arm64 runner).
