# Novatek

| | NA51068 | NA51103 |
|---|---|---|
| SoCs | NT98321, NT98323 (DVRs/NVRs) | NT98331, NT98332 (DVRs/NVRs) |
| Role | NVR: decodes network cameras | NVR: decodes network cameras |
| `VIGIL_PLATFORM` | `novatek` | `novatek` |
| HDAL | the NT9832x SDK's `libhdal.a` (+ `libvos.a`), static | the open libhdal ([OpenIPC/opennovatek](https://github.com/OpenIPC/opennovatek), `libraries/hdal`) |
| C library | musl | musl |
| UI format | ARGB8888, per-pixel alpha | ARGB8888, per-pixel alpha |
| Status | **experimental**: not run yet | **experimental**: run only in emulation ([qemu-bench](https://github.com/OpenIPC/qemu-bench)'s `nt98332` machine, the open kernel modules), not on hardware |

Up to 32 channels, decoded only while their tile is shown
(`dec_shown_only`). Channel *i* is three HDAL paths bound in the kernel:

    videodec IN(0,i) -> videoproc IN(i,0) OUT(i,0) -> videoout IN(0,i)

The decoder takes the camera's access units (`hd_videodec_send_list`); the
scaler writes the picture into the tile's rectangle of the display's video
plane (plane 0, YUV 4:2:0), fitted at the camera's display aspect ratio,
stretched over it, or covering it (`display.video_aspect`); the display
shows that window. The UI is the GUI plane above it (plane 1, `/dev/fb1`,
ARGB8888): tiles are pixels of alpha 0. Where no picture is, the video
plane is painted black.

At start vigild does what a board's own application does first: it lays
the memory pools out in the HDAL memory the kernel was given (asked of
`/dev/nvtmem0`; the decoders' pools grow with that memory), then sets the
display up at 1920x1080, 1280x720 or 1024x768 (the UI's size). The display
is set up once a process: another output mode takes effect at the next
start.

**The display's frames.** The video plane is not one buffer: vpd turns
through several frames of the plane's size, every frame-sized slot of
the `DISP0_IN` pool from its start (six at 720p in qemu-bench), the scaler
writing each window into each. vigild maps the pool once, uncached, paints
black into every slot where a window was (once at once, and once more
200 ms later: a picture already on its way still comes out at the old
rectangle), and reads the windows back from it.

**Snapshots and the zero channel.** A channel's picture for a snapshot
(`snapshot.source: nvr`) is its window as the display shows it, at the
size the scaler made it for the tile (624x352 in a 2x2 at 1280x720), as on
HiSilicon; the Console's video is each tile's window, drawn into the
screen under the UI. HDAL lends the frame the display reads
(`hd_videoout_pull_out_buf` through a running channel's line); where it
lends none, the first frame is read as it is, a few display frames behind
at most. The open libhdal lends none on the open modules: open_vpd has no
`VPD_GET_VG_BUFFER` ("vpd: unknown ioctl V 22"), so vigild logs once "the
display lends no frame (-11)" and reads the first frame.

**Digital zoom and fill** are the scaler's input crop
(`HD_VIDEOPROC_PARAM_IN_CROP`, on its 8 x 2 steps): the zoomed part of the
picture (`aspect_zoom`), or in fill its middle at the tile's shape
(`aspect_crop`), enlarged into the window. A crop changed while the line
runs is sent at once.

**Margins** (`display.margin_*`): the UI plane is scaled into the
output's inner rectangle by the display (`HD_VIDEOOUT_PARAM_FB_DIM` on
plane 1), and the tiles' windows are placed in it. The video plane is not
scaled the same way: in qemu-bench `FB_DIM` on plane 0 was taken and
showed no effect.

Not yet:

- **Colour** (`display.picture`): HDAL has no parameter for the display's
  colour. The LCD310 driver has its own (`LCD300_IOC_GET_IQ` /
  `SET_IQ`: brightness, contrast, sharpness; `SET_HUESAT`: six hue and
  saturation sectors, ioctls of the planes' `/dev/fb*`), outside HDAL; using them needs each
  control's neutral value (what the driver starts with on a board), and
  qemu-bench's display model has no colour stage to check them against.
- **Audio** (HDMI sound, talk from the recorder): the open libhdal's audio
  units (`hd_audioout_*`, `hd_audiocap_*`) return `HD_ERR_NOT_SUPPORT`. What
  vigil needs from it: `hd_audioout_init`, `_open(HD_AUDIOOUT_0_IN_0,
  HD_AUDIOOUT_0_OUT_0)`, the output's format (48 kHz, stereo, 16-bit:
  `HD_AUDIOOUT_PARAM_OUT`, as the NA51068 SDK's `audio_playback` sample
  sets it), its volume (`HD_AUDIOOUT_PARAM_VOLUME`) and
  `hd_audioout_push_in_buf` of PCM frames from a `HD_COMMON_MEM_USER_BLK`
  block, as its `user_audioout` sample does; for talk, `hd_audiocap_*` with
  `pull_out_buf`. Not written in vigil yet (nothing to run it against).
- **The zero channel's stream** (`zero_channel.stream`): needs the display
  read back into memory (`HD_VIDEOOUT_PARAM_WRITEBACK_BUF`; the LCD310
  driver has `LCD300_IOC_SET_WRITEBACK` / `SET_WBADDR_EX`), not in the open
  libhdal, then the encoder (`hd_videoenc`, which the open libhdal has).
  The Console's pictures do not need it. The platform's JPEG encoder for
  them (`hal_zero_jpeg`) could be `hd_videoenc`'s JPEG through
  `push_in_buf`; the pictures are encoded in software meanwhile.
- **Analog inputs** (VCAP on NA51068 DVRs, the AHD inputs of NA51103 DVRs):
  `hal_cap_*` over `hd_videocap` (the open libhdal has its capture host
  and its bound lines: videocap -> videoproc -> videoout for the tiles,
  videocap -> [videoproc ->] videoenc for recording) and the boards'
  decoder chips through `src/platform/afe`. Not started.
- **The hardware cursor**: LVGL draws the pointer. The LCD310 has a cursor
  plane (plane 2, `/dev/fb2`, 64x64; `LCD300_IOC_SET_IOCURSOR` to place
  and show it); HDAL has no call for it.

## Build

```sh
cmake -B build-nt --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-musleabihf- \
      -DCMAKE_SYSROOT=<firmware output>/staging \
      -DVIGIL_PLATFORM=novatek \
      -DNOVATEK_HDAL_INCLUDE_DIR=<the library's include dir> \
      -DNOVATEK_HDAL_LIB=<libhdal.a or libhdal.so>
#   NA51068 with the SDK's static library also: -DNOVATEK_VOS_LIB=<libvos.a>
cmake --build build-nt -j --target vigild
```

Use the headers that match the library: NA51103's and NA51068's differ
(`HD_VIDEOOUT_MAX_IN` is 128 on NA51103, 32 in the NA51068 SDK).

## Verified

Nothing has run on a board. In qemu-bench's `nt98332` machine, AArch32,
OpenIPC's 5.10 kernel with the open modules (opennovatek, NA51103) and the
open libhdal, at 1280x720, two NETIP cameras (`tests/netip_server.py`,
640x360 H.264 colour bars) in the 2x2 view:

- each tile shows its own picture with the UI over it, the empty tiles
  black; vigild stopped cleanly;
- `GET /api/v1/channels/<n>/snapshot.jpg?source=nvr`: a 624x352 JPEG of
  the tile's picture (`X-Vigil-Source: nvr`), the zoomed part while zoomed;
- the Console (zero channel) over its WebSocket: the screen with both
  tiles' video under the UI, matching the emulator's screen dump, with
  and without margins and zoom;
- margins of 5 %: the UI and the tiles inside 64,32 1152x656, black
  around them;
- digital zoom by the wheel (through the Console's input) about the
  tile's corner and its middle, up to 2.5x, and back to 1x with nothing
  left of the zoomed window;
- `display.video_aspect: fill` with 16:9 cameras in 16:9 tiles (no crop
  needed: the tile's whole rectangle); a fill that crops was not seen.
