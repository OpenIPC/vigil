# Novatek

| | NA51068 | NA51103 |
|---|---|---|
| SoCs | NT98321, NT98323 (DVRs/NVRs) | NT98331, NT98332 (DVRs/NVRs) |
| Role | NVR: decodes network cameras | NVR: decodes network cameras |
| `VIGIL_PLATFORM` | `novatek` | `novatek` |
| HDAL | the open libhdal built with `CHIPARCH=na51068` ([OpenIPC/opennovatek](https://github.com/OpenIPC/opennovatek), `libraries/hdal`), on the open kernel modules; or the NT9832x SDK's static `libhdal.a` (+ `libvos.a`) | the open libhdal (`CHIPARCH=na51103`), on the open kernel modules |
| On OpenIPC firmware | the `opennovatek` package (modules in `/lib/modules/<kernel>/novatek`, `load_novatek`, `libhdal.so.0`; the headers in staging `usr/include/hdal`): `nt98321_lite`, `nt98323_lite` | the same: `nt98331_lite`, `nt98332_lite`, and `nt98332-a64_lite` (AArch64 kernel and userspace) |
| C library | musl | musl |
| UI format | ARGB8888, per-pixel alpha | ARGB8888, per-pixel alpha |
| Status | **experimental**: run in emulation ([qemu-bench](https://github.com/OpenIPC/qemu-bench)'s `nt98321` machine, OpenIPC's `nt98321_lite` with the open kernel modules and the open libhdal: the display, decoding, snapshots, the Console); not run on a board | **experimental**: run in emulation ([qemu-bench](https://github.com/OpenIPC/qemu-bench)'s `nt98332` machine, AArch32, the open kernel modules) and on an NT98332 board (NBD80N36RA-KL-V3, `nt98332-a64_lite`: the display, decoding, the zero channel's stream) |

As many channels as the recorder has (NA51103: all of them; NA51068: 32,
its display's inputs), decoded only while their tile is shown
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
`/dev/nvtmem0`, whose answer each family lays out its own way: NA51103's
`ddr_id`, `base`, `size` of eight pointer- and long-sized words each,
NA51068's `base`, `size` of eight 32-bit words; the size is in the
command, so a kernel refuses the other family's with ENOTTY, and vigild
asks in the layout of the family it was built for first; the decoders'
pools grow with that memory), then sets the
display up at 1920x1080, 1280x720 or 1024x768, each at 60 Hz:
`display.output`'s mode, or with `auto` (or a mode not among those, another
refresh included) the UI's size (1280x720). The UI keeps its size: the GUI
plane is the screen's and vigil scales the UI into it (bilinear, from a
copy of what LVGL drew), the tiles and the hardware cursor mapped from the
UI's coordinates; on a screen of another shape (1024x768) the UI is
stretched over all of it, no bars (the Console maps a click over the whole
picture); camera windows start and end on 4-pixel steps, as libhdal places
the scaler's output, so scaled tiles meet at their dividers. LCD310's own
input scaler widened the ARGB8888 plane but did
not heighten it (an NT98332 at 1920x1080). The display is set up once a
boot: another output mode takes effect after a restart of the board.

**The display's frames.** The video plane is not one buffer: vpd turns
through several frames of the plane's size, every frame-sized slot of
the `DISP0_IN` pool from its start (six at 720p in qemu-bench), the scaler
writing each window into each. vigild maps the pool once, uncached, paints
black into every slot where a window was (once at once, and once more
200 ms later: a picture already on its way still comes out at the old
rectangle), and reads the windows back from it.

**Snapshots and the Console's video.** A channel's picture for a snapshot
(`snapshot.source: nvr`) is its window as the display shows it, at the
size the scaler made it for the tile (624x352 in a 2x2 at 1280x720), as on
HiSilicon; the Console's video is each tile's window, drawn into the
screen under the UI. HDAL lends the frame the display reads
(`hd_videoout_pull_out_buf` through a running channel's line; the open
libhdal does on open_vpd since its `VPD_GET_VG_BUFFER`, and vigild logs
once "the display lends its frames"). Where it lends none (an older
open_vpd: "vpd: unknown ioctl V 22", vigild logs "the display lends no
frame") or none comes within the wait (open_vpd lends a frame only as a
new picture arrives, so a pull waits while no stream moves), the first
frame of the plane is read as it is, a few display frames behind at
most.

**The zero channel's stream** (`zero_channel.stream`): LCD310's
write-back of the desktop (the video plane and the UI mixed, as the
monitor shows them), scaled by the display to the stream's size, into a
user block (`HD_VIDEOOUT_PARAM_WRITEBACK_BUF`, a get on the display's
control path), pushed into an encoder path of its own
(`hd_videoenc_push_in_buf`, H.264 High or H.265 Main, CBR at
`zero_channel.kbps`, a keyframe every two seconds) and its bitstream
pulled, `zero_channel.fps` times a second, from a thread; RTSP `/ch0` and
the Console's video as on the other platforms. At most the screen's size
and 1920x1080 (the write-back's limit; it only shrinks the desktop), width
and height multiples of 8. The encoder's reference pool (`ENC_REF_POOL`)
is laid out for 1920x1080 when the HDAL memory has room for it without
making the decoders' pools smaller, else for 1280x720, which then bounds
the stream too (vigild logs which at start). At 1920x1080 the write-back
needs open_flcd300-drv sharing LCD310's line FIFO among the planes
(OpenIPC/opennovatek#27): before that it wrote nothing. A library or driver without the write-back
refuses the first one (the vendor's NA51103 library answers -10; the open
libhdal before its write-back too; on NA51068 the open display driver has
no write-back and the open libhdal answers -11): vigild then logs "the display is not
written back here", `GET /api/v1/system/zero_stream` says so, and the
Console keeps its pictures.

**The Console's JPEG encoder** (`hal_zero_jpeg`): kvm.c's whole pictures
through `hd_videoenc`'s JPEG on a second encoder path, the picture copied
into a user block as 4:2:0 with the chroma Cr first; on NA51068, whose
JPEG encoder reads nothing else, in 16x16 macroblock tiles
(`HD_VIDEO_PXLFMT_YUV420_MB`: each macroblock's 256 bytes of luma, then
after the luma its 128 bytes of chroma pairs). Refused once (an
encoder without user pushes), kvm.c encodes in software from then on.

**The decoder's reduced copy.** On NA51103 each decoder also writes a
reduced copy of its pictures (its second pool), which the scaler may read
for a small window. On NA51068 the scaler never reads it (libhdal's
`sub_ratio_thld` 0, as the SDK's) and open_kflow_vpe refuses a job that
names one (a stream 720 or more wide: `kflow_vpe: vpe_putjob: ...
property 0x1 = 0x1010`, the tile black), so there vigild asks for none
and lays out no pool for it.

**Colour** (`display.picture`): HDAL has no colour parameter for the
display, in the vendor's library either; a board's own application
writes LCD310's colour blocks through the display driver's files,
`/proc/flcd300/{brightness, contrast, hue, hue_sat, sharpness, ce,
ygamma}`, `<plane> <values>` each, which the vendor's flcd300 and the open
`open_flcd300` both take. vigild writes planes 0 (video) and 1 (UI) the
same, so a preset looks alike on the tiles and the UI (as HiSilicon's CSC
on its video and graphics layers). The driver's own start is not the
picture unchanged (contrast enhancement on at strength 20, a gamma curve
loaded), so once the display is up vigild writes neutral: brightness 0,
contrast 128 (mode 0), hue 0 and saturation 128 in all six sectors (that
block off), sharpness off, contrast enhancement off, gamma off. vigil's
0..100 (50 unchanged) maps linearly on each side of 50: luma onto
brightness -127..127, contrast and saturation onto 0..255 (128 unity),
hue onto -45..45 degrees in every sector. Sharpness is not used, as on
HiSilicon (50 is "the display's own", here off; what the filter's gains
do above it is not known). Without the files (no `/proc/flcd300/contrast`)
the colour is left as it is and `display.picture` is reported as not on
this board.

**Digital zoom and fill** are the scaler's input crop
(`HD_VIDEOPROC_PARAM_IN_CROP`, on its 8 x 2 steps): the zoomed part of the
picture (`aspect_zoom`), or in fill its middle at the tile's shape
(`aspect_crop`), enlarged into the window. A crop changed while the line
runs is sent at once.

**Margins** (`display.margin_*`): vigil scales the UI into the output's
inner rectangle itself, as it scales it to the screen (the GUI plane stays
the screen's size, `nvt_ui_redraw`), and the tiles' windows are placed in
the same rectangle, black around them. The display's own scaler is not
used for either plane.

Not yet:

- **Audio** (HDMI sound, talk from the recorder): the open libhdal's audio
  units (`hd_audioout_*`, `hd_audiocap_*`) return `HD_ERR_NOT_SUPPORT`. What
  vigil needs from it: `hd_audioout_init`, `_open(HD_AUDIOOUT_0_IN_0,
  HD_AUDIOOUT_0_OUT_0)`, the output's format (48 kHz, stereo, 16-bit:
  `HD_AUDIOOUT_PARAM_OUT`, as the NA51068 SDK's `audio_playback` sample
  sets it), its volume (`HD_AUDIOOUT_PARAM_VOLUME`) and
  `hd_audioout_push_in_buf` of PCM frames from a `HD_COMMON_MEM_USER_BLK`
  block, as its `user_audioout` sample does; for talk, `hd_audiocap_*` with
  `pull_out_buf`. Not written in vigil yet (nothing to run it against).
- **Analog inputs** (VCAP on NA51068 DVRs, the AHD inputs of NA51103 DVRs)
  and **the hardware cursor**: not written; the plan is below.

## Plan: analog capture on NA51068 DVRs, and the hardware cursor

Nothing of this is written or run. Register values come only from the
decoder chips' tables `src/platform/afe` already has (generated from the
vendor drivers and datasheets, `docs/afe.md`); none is to be guessed here.

**Which HDAL.** The open libhdal built for NA51068 (opennovatek's
`src/na51068`: the entity-fd encoding, vpd and trigger structure sizes,
the pool table, `HD_VIDEOOUT_MAX_IN` 32 differ from NA51103), on the open
modules, as OpenIPC firmware ships it; the SDK's `libhdal.a` (+
`libvos.a`) on the boards' own modules still links. `hal_novatek.c`
builds and links against both open builds, and has run on NA51068's in
qemu-bench (below).

**The capture host, as a board's module_init sets it up** (the open
libhdal's `tools/hdal-cap.c`, `init_capture()`, is the worked example on
NA51103; NA51068's vcap differs in its VI count and modes):
`hd_videocap_drv_set` with `INIT_HOST` (each VI's mode: one channel, or
2 / 4 channels time-multiplexed on a port), `REGISTER_VI` per VI (its
source `XCAP<n>`, BT.656, the time-division mode and channel-id
extraction matching the decoder chip's port set-up, the latch edge, the
clock pin), `VI_VPORT` (clock inversion), `VI_CH_PARAM` `VCH_ID` per
channel (videocap device *n* is the channel with VCH id *n*) and
`VI_CH_NORM` per channel (its size, progressive / interlaced, the data
rate). These follow from what the decoder chip is set to send:
`afe_plan.c` already turns a mode (inputs x format) into each chip
port's multiplexing (`afe_port_cfg_t`); a NA51068 table maps chip port ->
VI (`XCAP<n>`) per board (from the board's own application or device
tree, not guessed), and the VI's TDM / channel-id settings from the
port's multiplexing.

**The decoder chips.** `afe_i2c_linux.c` on the board's I2C bus (the
Xiongmai DVRs reach theirs through `XmGpioI2c`: `afe_i2c_open_gpioi2c`;
which bus and address is per board), `afe_probe` and `afe_init`, then
`afe_plan` / `afe_plan_apply` for the mode in force
(`hal_mode_set`, Operation > Mode: every physical input used, the rate
capped rather than inputs dropped). The chips qemu-bench models on these
boards (`nt98321`: the AHB80N04R-MH's and AHB88N04R-LM's AHD decoder) are
where it can be run first.

**The lines**, as the open libhdal builds them (the vendor's graphs word
for word): live view `videocap -> videoproc -> videoout` into the
channel's window (the same window, crop and black handling as a decoded
channel: `place()`), recording `videocap -> [videoproc ->] videoenc`
(main stream at the input's size; the sub-stream `hal_cap_sub_start` a
second path through a videoproc at a quarter), the access units pulled
(`hd_videoenc_pull_out_buf` / `recv_list`) and handed to `hal_cap_cb`
from a thread, as `venc_reader.c` does on HiSilicon; `hal_cap_jpeg` a JPEG path
of the same capture; `hal_cap_signal` / `hal_cap_status` from the
decoder chip (`afe_detect`, `afe_video_loss`), not the capture. `hal_analog_caps`,
`hal_pic_set` (the chip's brightness etc.) and coax control are
`src/platform/afe`'s, SoC-neutral. The media memory: the capture and
encoder pools (`HD_COMMON_MEM_*` for VCAP out, ENC_OUT / ENC_REF) laid out
in `pools_init()` from the mode's budget, as `hi_dvr_plan` does.

**Order of work**: (1) `hd_videocap` live view of one input into its
tile in qemu-bench's `nt98321` machine; (2) all inputs of a mode; (3)
recording through `hal_cap_start`; (4) sub-streams and `hal_cap_jpeg`;
(5) the Mode table's budgets for NA51068.

**The hardware cursor.** LCD310's cursor plane (64x64, 4 bits a
pixel, 15 colours and transparent) carries the pointer
(`hal_ui_cursor_*` in `hal_ui_nvtfb.c`). HDAL has no call for it; the
display driver's `LCD300_IOC_SET_IOCURSOR` (the vendor's and
`open_flcd300-pip`'s alike) is issued on the GUI framebuffer vigil
already has open, `/dev/fb1`. Its argument, despite the `int` in the
command, is the kernel's `struct fb_cursor` at the kernel's word size
(72 bytes on 32-bit ARM, 104 on AArch64), so vigil must be built for
the kernel's width. The image and colour map are set once, then
`FB_CUR_SETPOS` with enable 1 / 0 places, shows and hides it. Positions
are mapped through the margins like the UI plane. A driver that refuses
the cursor leaves the pointer to LVGL, drawn in the UI plane. Run so
far on NT98332 (AArch64, opennovatek's driver), where vigild reports
the cursor plane in use, and in qemu-bench's `nt98321` (NA51068,
opennovatek's driver), where the pointer shows on the screen dump; the
vendor's driver not yet tried.

## Recorder detection

On NA51103 (NT98331, NT98332) the recorder looks at the cameras itself
([detection.md](../detection.md)): `nvt_detect.c`.

**What a board needs:**
- open_kdrv_ai with the user link-list commands and the CNN's shared SRAM
  given to the CNN (OpenIPC/opennovatek#28);
- OpenIPC/nvtnpu-models' `yolov8n.nvtm` in `/usr/share/vigil/models`
  (`VIGIL_MODELS` overrides the directory).

Without either, Recorder events says there is no engine.

**The pictures:**
- **Decoding:** a channel looked at gets a decoder of its own, unbound, on a
  free decoder path past the display's (HDAL has 64: one each for the
  shown channels, the rest for detection, so fewer channels can be looked
  at than shown on a recorder with more than 32). A thread decodes each access unit
  into a block of HDAL's user pool (user trigger: `push_in_buf`,
  `pull_out_buf`) and keeps the latest picture.
- **A look:**
  1. scales that picture to 640x384 (one videoproc device, user trigger
     too);
  2. NUE2 makes it the network's planar R, G, B in the model's arena
     (YUV mode 1, this platform's YUV420; the same size in and out);
  3. the CNN runs the network;
  4. `yolo.c` decodes the outputs.
- **Decoder channels:** the decoders count against open_h26xdec's
  `max_total_cam_ch` (32 by default; OpenIPC's nt98332 image sets 64):
  with every channel shown and looked at, the module wants 64.

**The memory:** the arena (7.8 MB), the scaled picture and per channel a
bitstream block and two pictures come from the user pool. `pools_init`
makes that pool 96 MiB larger when the board has the engine and the model,
out of the HDAL memory left over once the decoders' multiplier is set,
never at their expense.

**Measured on an NT98332** (AArch64, open modules, real cameras: three of
the board's eight streaming, at Normal):
- the CNN 15.4 ms a look (908 looks), NUE2 0.53 ms (911);
- 13 looks a second for the 12 asked;
- people found on two cameras, reported as their `human` events (origin
  `recorder`) and to `rec_human`'s rule.

### Faces

With `yunet-160x160.nvtm` (OpenIPC/nvtnpu-models) where vigild looks for
models (`models_path`: `models.path`, the disk's `vigil-models`, then
`/usr/share/vigil/models`), Recorder events offers Face
([detection.md](../detection.md#faces)). `nvt_face.c`, after the
detector's look, the picture still held:

1. for each person (the biggest four), the square on its top cut from the
   decoded picture and scaled to 160x160 by a second videoproc device
   (122);
2. NUE2 makes it the face network's planar R, G, B, the list the
   detector's with the size changed;
3. the CNN runs it; `yunet.c` decodes the twelve maps by their names in
   the model's tensor table, with its scales;
4. the faces mapped back to the picture, one found on two persons' crops
   kept once; the crops that had a face copied out for the event images,
   the detector's 640x384 frame read for them through an uncached mapping.

The face model is a second HDAL allocation (1 MB arena), loaded as the
detector's is, at the first look that asks for faces. The engine's
user-link-list mapping is the identity from 0: open_kdrv_ai refuses a
program below the mapping's start, and the face model's memory can lie
below the detector's. `VIGIL_FACE_PROBE=<dir>` runs every `.rgb` there
(160x160 planar R, G, B) through the face network once it is loaded and
logs the faces; `VIGIL_FACE_DUMP=<dir>` keeps the crops it is given (NV21).

**Measured on an NT98332** (nine cameras looked at for people, vehicles
and animals at Normal, two of them for faces too):
- nvtnpu-models' four checked person crops through the face network on
  the board: the faces of its reference decode, to the second decimal of
  a pixel and the third of a score, the CNN 1.6 to 1.9 ms a crop;
- a look's face stage, one person: 3.4 ms on average (scaler, NUE2, CNN);
  the detector's own look 26 ms; the engine 96 % used, as before;
- face events (origin `recorder`) and `rec_face`'s rule on a camera whose
  scene the detector takes for a person; those faces were false (a blurred
  close-up, scored 61 and 64), and no real face came into view of the
  cameras during the test. The board has no recording disk, so no event
  images were kept there; on the generic platform they are.

## Build

```sh
cmake -B build-nt --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-musleabihf- \
      -DCMAKE_SYSROOT=<firmware output>/staging \
      -DVIGIL_PLATFORM=novatek \
      -DNOVATEK_HDAL_INCLUDE_DIR=<staging>/usr/include/hdal \
      -DNOVATEK_HDAL_LIB=<staging>/usr/lib/libhdal.so
#   the open libhdal from the firmware's opennovatek package, either family
#   (its CHIPARCH follows the board); the NT9832x SDK's static library
#   instead: its include dir, libhdal.a, and -DNOVATEK_VOS_LIB=<libvos.a>
#   AArch64 (nt98332-a64): an aarch64 toolchain the same way, not tried yet
cmake --build build-nt -j --target vigild
```

Use the headers that match the library: NA51103's and NA51068's differ
(`HD_VIDEOOUT_MAX_IN` is 128 on NA51103, 32 on NA51068); the open
library's `make install` writes the built chip into `hd_chip.h`.

## Verified

Nothing has run on a board. In qemu-bench's `nt98332` machine, AArch32,
OpenIPC's 5.10 kernel with the open modules (opennovatek, NA51103) and the
open libhdal, at 1280x720, two NETIP cameras (`tests/netip_server.py`,
640x360 H.264 colour bars) in the 2x2 view. The first runs (the list
straight below) were on the open modules and libhdal before their display
pulls and write-back, and qemu-bench's models still taking 4:2:0 chroma
Cb first; the later ones (the second list) on opennovatek's open modules
and libhdal with the display pulls (open_vpd's `VPD_GET_VG_BUFFER`) and
`HD_VIDEOOUT_PARAM_WRITEBACK_BUF` (not merged there yet), in a qemu-bench
whose models hold 4:2:0 chroma Cr first (NV21) as the chips do (not
merged there yet either):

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

With the display pulls, the write-back and NV21:

- the tiles, snapshots and the Console show the bars in their colours
  (white, yellow, cyan, green, magenta, red, blue), the frames lent by
  `hd_videoout_pull_out_buf` ("the display lends its frames");
- the colour files read back neutral after start (brightness 0, contrast
  128 mode 0, hue 0, saturation 128 x6 with that block off, sharpness and
  contrast enhancement off, gamma off), on both planes; `soft` and `vivid`
  change the emulator's screen as expected on the tiles and the UI alike
  (`soft`: white 255 -> 240, black 0 -> 16; `vivid`: the UI's dark grey
  darker, its light grey lighter). qemu-bench's LCD310 applies brightness,
  contrast, hue and saturation (its own approximation of the hardware's
  arithmetic) but not contrast enhancement or sharpness: those two were
  only read back from the driver's files, never seen. Hue is not changed
  by any preset and was not looked at;
- the zero channel's stream: RTSP `/ch0` recorded with ffmpeg and decoded
  without an error, H.264 High 1280x720 at 10 fps (a keyframe every 20
  pictures) and H.265 Main 640x352 at 15 fps: the screen, both tiles'
  video and the UI, in its colours; stopped and started again with
  another codec and size; the Console's hello says `"stream": true`. A
  moving part of a tile may show twice in one picture (the write-back
  reading a frame the scaler is still writing; not looked at on
  hardware). Once, at 1280x720 with the host heavily loaded, the
  emulated encoder timed out a few pictures ("venc: job_code ...
  time-out") and the stream ran at about one picture a second until it
  was restarted; not seen again;
- on the earlier modules and libhdal (no pulls, no write-back): vigild
  logs "the display lends no frame" and reads the plane, snapshots and
  the Console work as before, the stream does not start ("the display is
  not written back here (HD_VIDEOOUT_PARAM_WRITEBACK_BUF: -1)", the
  zero_stream state saying so), the JPEG encoder refuses (-11) and kvm.c
  encodes in software;
- the Console's pictures with the JPEG encoder: no refusal logged and the
  pictures right in colour, but nothing counts which pictures the
  hardware made, so its use is not proven;
- twice of about ten boots, the kernel panicked as the two decoders
  opened (`open_h26xdec`'s `kdrv_videodec_h26x_open` calls `vzalloc`
  from the job callback's tasklet): an open-module bug, not vigild's.

### NA51068 (qemu-bench)

Not run on a board. In qemu-bench's `nt98321` machine (`-m 512M`), an
OpenIPC `nt98321_lite` image (its 4.9 kernel, opennovatek's open modules
and the open libhdal built for NA51068) behind OpenIPC's U-Boot, vigild
started by `S95vigil` with the defaults it writes, then with RTSP cameras
from qemu-bench's `fake-ipcam.py` (640x360 H.264 bars; a 1280x720 H.264
and a 1280x720 H.265 test picture):

- the HDAL memory read from `/dev/nvtmem0` in NA51068's layout ("HDAL
  memory 0xa000000 + 0x16000000, decoder pools x2, zero channel up to
  1920x1080"), with no "unknown cmd" from the kernel; before, vigild
  stopped at "no HDAL memory base: Not a tty" (`nvtmem: unknown cmd
  0x80604d08`), as on an NT98321 board;
- the UI in the 2x2 view at 1280x720, and after a restart of the board at
  `display.output: 1920x1080@60`, the pointer on the display's cursor;
- two cameras decoded into their tiles at once, H.264 640x360 with H.264
  1280x720, and with H.265 1280x720, in their colours. Before this
  change the decoder was still asked for its reduced copy, and then the
  1280x720 tile stayed black (`property 0x1 = 0x1010` / `0x1013`) and the
  display stopped;
- `GET /api/v1/channels/1/snapshot.jpg?source=nvr`: the tile's 640x360
  picture in its colours ("the display lends its frames");
- the Console over its WebSocket: the screen with the tile's video under
  the UI, its pictures from the JPEG encoder in macroblock tiles (no
  refusal logged; before, "JPEG encoder 1280x720: -10" and kvm.c encoded
  in software);
- `zero_channel.stream` on: refused, "the display is not written back
  here (HD_VIDEOOUT_PARAM_WRITEBACK_BUF: -11)", the Console keeping its
  pictures.
