# HiSilicon

Four HiSilicon recorder platforms are supported. They share code in
`src/platform/hisilicon/common/`:

- `hi_display.c`: the MPP system (SYS/VB), the VO display device, the
  video layer and HDMI.
- `hal_ui_hifb.c`: the UI on the hifb framebuffer.
- `hal_hi_mpp.c`: the whole HAL of hi3536dv100, hi3521a and hi3521dv100,
  whose MPP is one generation (VO layers, private decoder pools, VPSS group crops);
  each SoC's differences are its `hi_soc.h`.
- `src/platform/afe/afe_host.c` (shared with Novatek): a DVR board's decoder chips through the
  [analog front end](../afe.md) (hi3521a, hi3521dv100; hi3520dv200 has
  the same steps in its `hi_video_pipe.c`).

| | hi3536dv100 | hi3520dv200 | hi3521a | hi3521dv100 |
|---|---|---|---|---|
| Role | NVR: decodes network cameras, up to 16 on HDMI and VGA | NVR, and DVR: four analog inputs encoded, with network cameras beside them | NVR, and DVR: up to eight analog inputs (the Hi3520DV300 too, on two ports: Xiongmai's AHB7004T-MH-V2) | NVR (H.264 and H.265), and DVR: up to eight analog inputs (Hi3521DV100; four on the Hi3520DV400) |
| `VIGIL_PLATFORM` | `hi3536dv100` | `hi3520dv200` | `hi3521a` (`HI3521A_MODEL` hi3521a or hi3520dv300) | `hi3521dv100` (`HI3521DV100_MODEL` hi3521dv100 or hi3520dv400; hi3536cv100: [below](#hi3536cv100-nvr)) |
| SDK | Hi3536DV100_SDK_V2.0.2.0, linked statically | MPP V2.0.5.1 from the OpenIPC toolchain | Hi3521A_SDK_V1.0.5.0, linked statically | Hi3521DV100_SDK_V2.0.4.0, shared, through glibc-compat |
| C library | glibc | musl | glibc | musl |
| UI format | ARGB8888 | RGB565 | ARGB8888 | ARGB8888 |
| Status | verified on hardware | NVR verified on hardware; DVR: only 4x AHD 720P25 with vigil driving the NVP6134 (capture, display, main and sub-streams, JPEG snapshots, signal) ([Verified](#verified-1)) | cross-built; the UI in emulation; nothing on hardware ([below](#hi3521a-hi3521a-and-hi3520dv300)) | cross-built; the UI in emulation; nothing on hardware ([below](#hi3521dv100-hi3521dv100-and-hi3520dv400)) |

On all of them, video and UI are separate hardware layers. VO shows the video
(decoder or input → VPSS scaler → VO channel per tile). The UI is drawn in
hifb `/dev/fb0` above it, and tiles are made see-through with hifb's
colour key: the UI paints them magenta (`0xFF00FF`), and the hardware shows
the video wherever it sees that colour.

## The Mode's table (every SoC here)

Operation > Mode's NVR table comes from the shared model
([detection.md](../detection.md#what-fits-the-modes-trade)). These SoCs
have no analytics engine, so the page says so once and shows the
decoders' memory per row. The video memory is the MMZ's total as
`/proc/media-mem` says it (`hi_mmz_total_kb`).

hi3536dv100, hi3521a and hi3521dv100 (`hal_hi_mpp.c`) count a decoder as
a user's Hi3536DV100 listed its three: 1.6 bytes a pixel for each picture
(the reference frames and two more), 2.75 for its stream buffers and
608 KiB. Every layout's part is `mmz_base_mb`. Only the tiles on the screen
are decoded, so a row needs the larger of its grid and one main stream.
These figures are **estimated** on the other SoCs, and for larger pictures
and more reference frames than that board's: no NVR row here has been
measured for this table.

hi3520dv200 counts its memory plan's IP decoders at 1080p, as measured on
the Xiongmai DVR, up to four cameras; an NVR of five to eight counts one
at 1080p and the others at their sub-streams' size (`HAL_SUB_W` x
`HAL_SUB_H`), eight decoders at most. A board with analog inputs keeps
the DVR table, where nothing is traded.

## A keyframe decoded on the side (every SoC here)

`hal_dec_still` (a snapshot at the main stream's size with `source=nvr`,
a Day summary tile's picture of a recording) decodes one keyframe on a
VDEC channel past the tiles', bound to nothing, and destroys it before it
returns:

- hi3536dv100, hi3521a, hi3521dv100 (`hal_hi_mpp.c`): the last VDEC
  channel (`VDEC_MAX_CHN_NUM - 1`: 31 or 63, the tiles 0..15) with its
  own private pool (VBSource=1: the keyframe's references and one more),
  its pictures linear and uncompressed (`VDEC_CHN_PARAM_S`) so the CPU
  reads them as rows, `VIDEO_DISPLAY_MODE_PLAYBACK`, the keyframe sent with
  `bEndOfStream`, the picture taken with `HI_MPI_VDEC_GetImage` and
  copied (`hi_pic_copy`, NV21 to planar). Refused with the MMZ it needs
  when `CreateChn` finds no room. Hi3521A has no H.265 decoder: an H.265
  camera's still is its tile's picture;
- hi3520dv200: VDEC channel 8 (past the eight tiles). It runs only while
  fewer than the mode's eight network decoders are open; where the MMZ
  has no room for its picture `CreateChn` refuses it. H.264 up to
  1920x1080.

Compiled for hi3521a, hi3521dv100 and hi3520dv200 against their SDKs'
headers (hi3536dv100's compiled, not linked: its libraries are glibc's).
**None has run on a board.**

## hi3536dv100 (NVR)

Up to 16 channels (the video layer's VHD_MAX_CHN_NUM), shown on HDMI and
VGA together (DHD0 drives both at one timing). How many a board runs is
the Mode's: Operation > Mode offers 1, 4, 8, 9 and 16 channels as far as
the board's RAM can hold them, and applying one sets the memory split
(`osmem`, [architecture.md](../architecture.md#mode-and-capabilities), "An
NVR's split"; also at start, `mode.auto_split`). Only the tiles on the
screen are decoded. The figures are a user's board's `/proc/media-mem`
(2026-12-26, 1080p, three H.265 cameras with one reference frame): 32 MB
beside the decoders, 22728 KiB for 2304x1296 and 27656 for 2560x1440. Of
256 MB, 16 channels at 8 MP get 160 MB for the video and 96 for Linux; at
12 MP 176 and 80. **Not run on a board yet:** the split per mode, decoding
only what is shown and the fall-back to the sub-stream. A user's board,
with OpenIPC's U-Boot and the lite image, offered the 16-channel rows and
showed vigil on VGA (reported 2026-12-05); the quad view is the row in
`verified` (256 MiB, split 128/128), the others still show "not
verified" until their output is posted.

### What you need (none of it is in this repository)

- **The SDK** `Hi3536DV100_SDK_V2.0.2.0`: headers and static libraries
  (`mpp/include`, `mpp/lib`), and `mpp/ko/hi3536dv100_vfmw.ko`.
- **A cross toolchain** for `arm-openipc-linux-gnueabi` (glibc), e.g. the
  one an OpenIPC firmware build for hi3536dv100 produces in
  `output-hi3536dv100/host/`.
- **libyaml for the target** (`yaml.h`, `libyaml.so`): the configuration
  file is YAML. `cmake/toolchains/cross.cmake` looks in the toolchain's
  sysroot (OpenIPC firmware builds with `yaml-cli` have it); otherwise add a
  firmware build's staging directory with `-DCMAKE_FIND_ROOT_PATH=<firmware>/output/staging`,
  or give `-DLIBYAML_INCLUDE_DIR=… -DLIBYAML_LIBRARY=…`.
- **libmbedcrypto for the target** (`mbedtls/gcm.h`, `libmbedcrypto.so`,
  mbedTLS 2.28 or 3.x, built with `MBEDTLS_PKCS5_C`): it seals the
  passwords vigild keeps ([security.md](../security.md)). OpenIPC images
  with vigil carry it (`mbedtls-openipc`); found the same way as libyaml
  (the staging directory, or `-DMBEDCRYPTO_INCLUDE_DIR=…
  -DMBEDCRYPTO_LIBRARY=…`).
- **Kernel modules**: the OpenIPC `hi3536dv100_lite` image with vigil
  ships them (`hisilicon-osdrv-hi3536dv100`, loaded at boot). Without it,
  build them with [openhisilicon](https://github.com/OpenIPC/openhisilicon)
  for this SoC (`open_*.ko`: OSAL from source, the MPP modules relinked
  from the SDK).
- **The kernel's input layer** for a USB mouse and keyboard
  (`CONFIG_INPUT`, `CONFIG_INPUT_EVDEV`, `CONFIG_HID`,
  `CONFIG_HID_GENERIC`, `CONFIG_USB_HID`).
- **A patched `hi3536dv100_vdec.ko`** if the chip is revision 2. Check
  with `devmem 0x12050EE0`: bits 31:24 are the revision. The stock SDK
  module reads `0x12060024` and silently refuses every frame when the value
  there is above 1. Decoding then never starts, with no error. A copy of
  the module with that check bypassed works.

### Build

```sh
cmake -B build-hi3536 --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-gnueabi- \
      -DVIGIL_PLATFORM=hi3536dv100 -DHI3536DV100_SDK=<sdk root>
cmake --build build-hi3536
```

This gives `vigild` and `fbtest`, a framebuffer smoke test that draws
colour bars through hifb. Both link the SDK statically, so the board only
needs glibc.

Alternatively, build against the headers and the shared `libmpi.so`
family, as the OpenIPC firmware ships them. The firmware ships the libraries
in `/usr/lib` (`hisilicon-osdrv-hi3536dv100`), and openhisilicon carries the
SDK headers (`kernel/include/hi3536dv100`):

```sh
cmake -B build-hi3536 --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-gnueabi- \
      -DVIGIL_PLATFORM=hi3536dv100 \
      -DHI3536DV100_INCLUDE_DIR=<openhisilicon>/kernel/include/hi3536dv100 \
      -DHI3536DV100_LIB_DIR=<firmware>/general/package/hisilicon-osdrv-hi3536dv100/files/lib
```

`vigild` then links `libmpi.so`, `libhdmi.so`, `libjpeg.so` and the three
audio libraries dynamically.

### Load the modules

From the build machine:

```sh
KMOD_DIR=<openhisilicon>/kernel \
HI3536DV100_SDK=<sdk root> \
VDEC_KO=<patched>/hi3536dv100_vdec.ko \
CROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-gnueabi- \
scripts/hisilicon/stage_mpp_hi3536dv100.sh root@<nvr>
```

The script strips the modules, copies them with
`load_mpp_hi3536dv100.sh` to `/tmp/mpp/kmod` on the board, and loads
them. Nothing is written to flash, so after a reboot you run it again. If
`/dev/fb0` already exists, it does nothing.

Two settings in the load script matter:

- **MMZ** (the memory the media hardware uses) is one zone covering all
  RAM above the kernel's `mem=`. On a 256 MiB board with `mem=128M`, that
  is 128 MiB.
- **`vdec.ko VBSource=1`**: each decoder channel gets its own picture
  pool, sized from that camera's SPS (resolution and reference count). One
  shared pool sized for the largest camera does not fit: with two 5 MP
  cameras it already exceeds 128 MiB. Sized per camera, 1080p + two 5 MP
  H.265 + an H.264 stream use about 87–113 MiB.

### Run

```sh
scp -O build-hi3536/vigild root@<nvr>:/tmp/
ssh root@<nvr> '/tmp/vigild -o /mnt/rec \
    -c rtsp://user:pass@cam1/stream=0 -c rtsp://user:pass@cam2/stream=0 \
    -c netip://admin:@cam3:34567/'
```

`-o` should point at real storage (a disk or SD card). If you record to
`/tmp`, the RAM fills up, and the writer starts deleting old segments to
keep 10% free.

To check health while it runs:

- `cat /proc/umap/vdec`: the decoder error counters should stay at 0.
- `cat /proc/umap/vpss`: `VdecLost` should stay at 0.
- `cat /proc/media-mem`: how much MMZ is in use.

### Output resolution, margins, picture and HDMI sound

The UI is laid out on a 1280x720 screen, always; `display.output` picks
the timing VO sends to HDMI:

| `display.output` | VO | HDMI |
|---|---|---|
| `auto` (default) | the monitor's native mode, when it is one of these | |
| `1280x720@60` | `VO_OUTPUT_720P60` | `HI_HDMI_VIDEO_FMT_720P_60` |
| `1280x720@50` | `VO_OUTPUT_720P50` | `HI_HDMI_VIDEO_FMT_720P_50` |
| `1920x1080@60` | `VO_OUTPUT_1080P60` | `HI_HDMI_VIDEO_FMT_1080P_60` |
| `1920x1080@50` | `VO_OUTPUT_1080P50` | `HI_HDMI_VIDEO_FMT_1080P_50` |
| `1280x1024@60` | `VO_OUTPUT_1280x1024_60` | `HI_HDMI_VIDEO_FMT_VESA_1280X1024_60` |
| `1440x900@60` | `VO_OUTPUT_1440x900_60` | `HI_HDMI_VIDEO_FMT_VESA_1440X900_60` |

`auto` opens the HDMI transmitter before VO starts and reads the sink's
capability (`HI_MPI_HDMI_GetSinkCapability`: `bConnected`, `bIsRealEDID`,
`enNativeVideoFormat`), waiting up to 1.5 s for a monitor that is there to
answer; without one it is 1280x720@60. The video layer runs at the
output's own size and each tile is mapped to it (`overscan_map`), so in
2x2 at 1080p VPSS hands VO 960x540 pictures, not 640x360 enlarged. A
switch (`hal_display_set_mode`) stops HDMI, disables the VO channels, the
video layer and the device, starts them again at the new timing, places
every tile and turns HDMI on; the VPSS bindings stay, and the decoders run
on. If the new mode fails, the old one is set again the same way.

VO refuses to enable or move a channel onto an enabled channel's
rectangle (`ERR_VO_CHN_AREA_OVERLAP`, 0xa00f806b), and the core moves a
new layout's tiles one at a time: a tile that would lie over one not moved
yet switches that one off first, which comes back on as soon as its own
place is free. Coming back from full screen, every tile is on again once
the last has moved.

The UI layer cannot be scaled by hifb here: `HIFB_CAPABILITY_S.bVoScale`
is 0, and `FBIOPUT_SCREENSIZE` larger than the display only shows more of
the buffer. So hifb runs at the output's size (its 8100 KiB hold one
1920x1080 ARGB8888 buffer) and vigild draws the UI into it itself
(`hal_ui_hifb.c`): LVGL renders the 1280x720 screen into its own band
buffers, a copy of the screen is kept, and each band is scaled into the
framebuffer, bilinear, except where one of the four pixels blended is the
colour key: there the nearest pixel, so the key stays exact (a filtered
edge would show pink round the tiles). At 720p without margins it is a
plain copy. Text over the video is anti-aliased on its dark outline: the
outline is hard-edged (it stands on the key) and covers every pixel the
glyph touches, so the text's soft edges blend into it, not into the key.

Margins (`display.margin_*`) shrink the rectangle the screen is mapped
into: tiles and UI move into it, the rest of the framebuffer holds the key
and shows the video layer's black. Picture presets are VO's CSC
(`HI_MPI_VO_SetVideoLayerCSC` and `HI_MPI_VO_SetGraphicLayerCSC` on G0,
luma, contrast, hue and saturation, 50 their unity), the matrix each layer
reports kept; VO has no sharpness control, so that value is not used.
VO forgets its CSC when the device stops: a new mode sets it again.

HDMI sound: AO device 1 at 48 kHz, 16-bit stereo (I2S master, 1024
samples a frame, 8 frames), which the transmitter takes over I2S
(`enSoundIntf` I2S, 48 kHz, `bEnableAudio` set when HDMI starts); AO takes
stereo as one buffer per channel, so the core's interleaved PCM is split.
The volume is `HI_MPI_AO_SetVolume` (0 muted, 1..100 as (v - 100) / 2 dB),
as on SigmaStar.

### Zero channel and snapshots

The zero channel's video stream and JPEG encoder on hi3536dv100, hi3521a
and hi3521dv100 (`common/hi_zero_mpp.c`): VO's writeback with the device
as its source (`HI_MPI_VO_SetWbcSource`, `VO_WBC_SOURCE_DEV`, which the
SDK's reference describes as the video layer overlaid with the graphics
layer) bound to a VENC channel (14 on hi3536dv100, 17 on the others;
JPEG one after it), at most the output's size (WBC only scales down),
width and height multiples of 16 as on hi3520dv200; H.265 where the SDK
has its encoder (hi3536dv100, hi3521dv100). Cross-built; not run on a
board, and qemu-bench's models of these SoCs have no VO writeback or
VENC.

The [zero channel](../api.md#zero-channel) draws the UI from LVGL's own
pixels (`src/app/kvm.c`) and asks the platform for the video under its
holes (`hal_display_grab`). VO has no composed picture to read: it mixes
its channels into the output as it scans it out, one region per channel
read from VPSS's pictures. Its write-back (`HI_MPI_VO_GetScreenFrame`,
WBC) would write the whole output to memory every frame. What it does
have is the picture each channel shows: `HI_MPI_VO_GetChnFrame` lends it,
already scaled by VPSS to the channel's rectangle (and cropped, in fill
or under a digital zoom). So for each tile on screen vigild borrows that
picture, maps it (`HI_MPI_SYS_MmapCache`, then `HI_MPI_SYS_MflushCache`:
VPSS wrote it behind the CPU's cache), scales it (nearest pixel,
`hi_pic.c`) into the screen where VO shows it, and hands it back at once.
Where VO shows it is the channel's rectangle on the output, the picture's
place in it (`chn_video`: the fitted rectangle, the tile, or VO's own fit
at the picture's shape while the core has not said), mapped back through
the margins to the 1280x720 screen. Nothing is kept and the video path
does not change, so with no viewer connected it costs nothing
(`hal_display_grab_keep` only lets the reads through). The pictures are
`PIXEL_FORMAT_YUV_SEMIPLANAR_420` (V before U), linear and uncompressed:
VO's video layer takes compressed pictures only when told to
(`HI_MPI_VO_SetVideoLayerCompressAttr`), which vigild never does; any
other picture is logged once and its tile stays black.

A snapshot taken by the recorder (`hal_display_still`, when the camera
cannot give one) is the same borrowed picture copied whole, at the size
VPSS scales it to for its tile; a channel without a tile on screen has
none.

### Talk

Talking to a camera from the recorder (`src/app/talk_local.c`) needs the
board's own audio input (`hal_audio_in_*`). The Hi3536DV100 has one AI
device (`AI_DEV_MAX_NUM` 1), an I2S port with nothing on the chip behind
it: the chip's codec (`hi_acodec`, `acodec.h`) is a DAC only, AO device
0's line out. A microphone or line input therefore needs a codec on the
board, and the one the SDK has a driver for on this chip is TI's
TLV320AIC31 on I2C 0 at 0x30 (`extdrv/tlv320aic31`, openhisilicon's
`open_tlv_320aic31.ko`). That module refuses to load when the chip does
not answer, so its device, `/dev/tlv320aic31`, is what vigild looks for
at start: with it `hal_caps()->audio_in` is 1 and the UI offers talk,
without it 0. Opening the input resets the codec, makes it the I2S
slave of AI at the asked rate (16 kHz, else 8 kHz; the driver's
`SET_CTRL_MODE`, `SET_TRANSFER_MODE`, `SET_ADC_SAMPLE`/`SET_DAC_SAMPLE`,
as the SDK's audio sample does) and starts AI device 0 as I2S master,
16-bit, two mono slots, 20 ms frames; channel 0, the left, is read. The
driver's reset routes IN1L and IN2L to the left ADC at 0 dB.

The OpenIPC image does not carry `open_tlv_320aic31.ko` and
`load_hisilicon` does not load it, so on that image vigild reports no
audio input. A board with the codec needs the module built
(openhisilicon has it) and loaded after the audio modules. Which NVR
boards carry the codec and wire it to a connector is not known here;
written from the SDK's headers and the driver's source, not run on a
board.

### Verified

On a revision-2 Hi3536DV100 NVR running the OpenIPC lite image, with four
cameras: RTSP 1080p H.265, two RTSP 5 MP H.265, and a NETIP H.264 stream.
The decoder error counters stayed at 0, MMZ use was 113 MiB, and the
recordings decoded cleanly. The HDMI output was captured with an HDMI
capture input and showed live video in all four tiles with the UI on top.

2026-11-30, on the lab's Hi3536DV100 DEMB NVR (W25Q128, `mem=128M`), an
`hi3536dv100_lite` image from OpenIPC/firmware#3012 (the input layer in
the kernel, vigil from main), then this platform's output work run from
NFS, three RTSP cameras (H.264 1080p, H.265 2592x1944 and 2592x1920), a
USB mouse and a 1080p monitor without speakers. Seen on the monitor by
the person at it:

- a fresh image: vigild writes its defaults, the USB mouse's pointer
  moves (`input: /dev/input/event0 ( USB OPTICAL MOUSE): mouse`), live
  video in the tiles, a camera full screen;
- `auto` read the monitor's EDID (`NativeFormat 1080P_60` in
  `/proc/umap/hdmi0_sink`) and started 1080p60: the UI over the whole
  screen, lined up with the tiles, VPSS outputs 960x540 a tile; MMZ use
  117 of 128 MiB with three decoders;
- 1080p to 720p and back while running (through the API): picture, UI,
  tiles and live video right at both; the decoders' error counters at 0
  throughout;
- 5% margins on every side: everything inside a black border, lined up;
  Vivid: stronger colour; a camera full screen and back to 2x2 with all
  three tiles' video;
- the text over the video smooth, with no fringe round it.

HDMI sound was not heard: the monitor has no speakers. AO device 1 took a
6 s 1 kHz tone at 48 kHz stereo in real time (281 frames, none refused)
with the transmitter set for I2S 48 kHz 16-bit 2 channels
(`/proc/umap/hdmi0_ao`).

Not verified yet: `display.video_aspect: fill` (the VPSS group crops the
decoded picture to the middle the tile shows, `HI_MPI_VPSS_SetGrpCrop`,
offsets and sizes multiples of 4, and the VO channel stretches that over
the tile; only compiled), and the 1280x1024, 1440x900 and 50 Hz modes. The
hi3520dv200 does not place pictures by their shape at all.

**Zero channel, snapshots and talk: in emulation only.** qemu-bench's
`hi3536dv100` machine (with `hisi-vou` and `hisi-hdmitx`) runs the
`hi3536dv100_lite` image with the SDK's modules loaded, but decodes
nothing: VDEC, VPSS and the audio interface are register banks there, so
no camera picture reaches VO and no sound moves. With two NETIP test
cameras (`tests/netip_server.py`) vigild opened both decoders, and a
zero-channel viewer got the UI with black tiles. A test program then
sent VO channel 0 a 640x360 NV21 picture of four colour bars
(`HI_MPI_VO_SendFrame`, its VPSS binding taken off for the while): the
zero channel showed the bars in CAM1's tile, in their colours, at
0,0 640x360, and `GET /api/v1/channels/1/snapshot.jpg?source=nvr` gave
a 640x360 JPEG of them (`X-Vigil-Source: nvr`); channel 2, with no
picture in its VO channel, got `503`. At 1920x1080 with 5% margins, a
592x486 picture in channel 1 (CAM2, 11:9, fitted) came out centred in
its tile, 440x360 at 738,0, as the screen has it. Talk: without
`/dev/tlv320aic31` the UI offers none; with a stand-in device node (not
the codec) the codec's set-up failed and was logged, and with that
set-up skipped (a test build) AI device 0 started at 16 kHz mono and
talk ran until it said the input gave no sound, as it must where nothing
moves the samples. HDMI sound in the same run: AO device 1 opened and
took frames until its buffer was full. What a board has to show: real
pictures through VO's `GetChnFrame` (their format, and the cost of
reading them while video plays), and the codec's input.

**RAID: in emulation only** ([management.md](../management.md#raid)).
The `hi3536dv100` machine of [qemu-bench](https://github.com/OpenIPC/qemu-bench)
(OpenIPC's QEMU models), with a disk on its AHCI port (attached
as `-device ide-hd,bus=ide.0`: the machine wires no `if=ide` drive) and
two `usb-storage` disks: a RAID 5 of the three made and recorded onto, a
USB member pulled, a fourth disk rebuilt onto, a reset in the middle of
the rebuild, the array assembled degraded and the rebuild finished. The
hi3520dv200 image has the same md modules and mdadm (its 3.0.8 kernel's
md); nothing of it has run, in emulation or on a board.

## hi3520dv200 (NVR, and a DVR with analog inputs)

**NVR:** network cameras decoded into the tiles (VDEC → VPSS → VO), with
the output's modes, `auto`, margins and picture presets as on
hi3536dv100, and the pointer on hifb's cursor layer (`/dev/fb3`). H.264
only (no H.265 decoder on this SoC), up to 1920x2048, eight cameras
(three at 1080p at most; from five on their sub-streams in the grid,
so those cameras need one).
HDMI sound with its volume, the zero channel with the video under the UI.

**DVR:** the analog cameras of a board's Nextchip decoder chip (`protocol:
capture`, `channel` 0 … 3), as the [Mode](../architecture.md#mode-and-capabilities)
says: how many inputs, at which format, and how many network cameras
beside them (up to eight channels: four inputs and four decoded cameras;
"4x720P + 2xIP 1080P"). vigild drives the chip itself, through its
[analog front end](../afe.md) over `/dev/gpioi2c` (the vendor's
`nvp6134_ex`/`nvp6114_ex` must not be loaded: both would select the
chip's register banks). Per mode, `src/platform/hisilicon/hi3520dv200/`:

- **The chip** (`hi_video_pipe.c`): found by its ID (`afe_probe`: an
  NVP6134C, NVP6114, NVP6158C, NVP1914/1918 at 0x60-0x66), its formats
  giving the Mode's columns (`hi_dvr_budget`: those the chip takes and VI
  can capture, all four inputs or two). At start every input is set to
  the mode's format, 25 or 30 fps and AHD, TVI or CVI as the cameras
  already plugged in say (`afe_detect`, `afe_plan_vote`), and each port
  to the plan's multiplexing (`afe_plan`: the fewest inputs a port on
  VI's two ports at 148.5 MHz at most): 720P, 720N, 1080N and 960H/D1
  2-mux, 1080P 1-mux (two inputs).
- **VI** (`hi_dvr_plan.c`, `hi_dvr_vi`): port k on VI device k, its bus
  byte (device 0 bits 31:24, device 1 bits 23:16); in 2-mux channels 4k
  and 4k+2 (the second bound to way 1 and converting 4:2:2 itself, as the
  SDK's `SAMPLE_VI_MODE_4_720P`), in 1-mux channel 4k; 720P port mode for
  the HD formats, D1 mode (interlaced, both fields) for CVBS. The bus's
  bit order is found at start (Xiongmai boards wire it reversed).
- **Display:** each input's VPSS group (32 + the input, apart from the
  decoders' 0-7, so analog inputs and decoded cameras run together) bound
  to its channel's VO tile and placed like a network camera's. Playback,
  which borrows the live view's channels, parks the input and gives it
  its tile back when it is done.
- **Encoding:** an H.264 encoder per input bound straight to its VI
  channel at the captured size (2 Mbit/s at 720P, in proportion
  otherwise), and, when an input's sub-stream is recorded
  (`record_sub`), its VPSS group's PRE0 channel, which scales to the
  encoder bound to it (a quarter of the picture), into a second encoder,
  as the SDK's 720p sample (`sample_venc`) takes its sub-stream. Not VI's
  minor output: on Hi3520D that is "MixCap", the channel's frames shared
  between the two outputs by frame rate, and its driver refuses a minor
  height other than the capture's (`SetChnMinorAttr` 0xa0108003, illegal
  parameter: "it must be same as stCapRect.u32Height:720 when enCapSel:2"
  in `/dev/logmpp`). Their access units go into the recording pool like
  a camera's.
- **Signal:** each chip's video loss read once a second, an input's
  detected format every few seconds: the channel says "no signal"
  (status `no_video`) or its format (`AHD 720P25`).
- **Snapshots** of an input: a JPEG channel bound to its VI channel for
  one picture (`HI_MPI_VENC_StartRecvPicEx`), at the captured size. Its
  stream buffer is at least the picture's pixels: `jpege.ko` refuses less
  (`CreateChn` 0xa0078003, "Buffer [460800] not enough!At least 921600"
  at 1280x720).
- **Pools** (`hi_dvr_pools`): the histograms, five blocks of the
  captured picture an input (at least a 2x2 tile's size, for VPSS's
  tiles), three of the sub-stream's, and the decoders' 720p blocks (12
  for an NVR, as it ran; three a camera beside inputs).

The firmware has to bring the decoder up before vigild starts: on the
Xiongmai NVP6134 board, release its reset (pin mux `0x200F00C0` = 0,
GPIO1_2 high) and clock it at 27 MHz (`PERI_CRG11` bits 19:18 = 01; the
SDK's default, 54 MHz, leaves it blind). load_hisilicon finds the chip by
probing: it loads the NVP6134's driver to see whether a chip answers, and
when none does releases GPIO1_2 and tries again; with still none, the pin
is put back as it was (on boards without the chip it is the temperature
sensor's line, `TEMPER_DQ`). On a vigil image the driver the probe loaded
is taken out again and no vendor chip driver stays loaded; `gpioi2c` does.

**Flash:** a `hi3520dv200_lite` image with vigil is about 8.5 MB
(firmware.bin), so vigil on a DVR needs 16 MB of flash, which is what that
board configuration builds for. An 8 MB board (the Xiongmai test DVR is
one) runs vigild only for testing: from an NFS mount on a kernel booted
from U-Boot. Not from `/tmp`: with 32 MB for Linux the copy in RAM leaves
too little, and the board stopped answering when tried.

**Memory split:** the Mode sets U-Boot's `osmem` (Linux's share;
load_hisilicon gives the rest of `totalmem` to the MMZ, `mmz.ko` at
`0x80000000 + osmem`, any whole MB) and reboots. The MMZ a mode gets is
what it allocates, worked out from its parts (`hi_dvr_mode_mmz_kb`,
`hi_dvr_plan.c`), and a 2 MiB margin, in whole MB; Linux has the rest.
The parts as `/proc/media-mem` lists them on the Xiongmai DVR (every
allocation whole 4 KiB pages), the formulas checked against 4x720P,
4x960H, 4xD1, 4x720N, 2x720P with an IP 1080P camera and 2x960H with two,
to the KiB (`tests/test_dvr_plan.c`):

| Part | MMZ | 4x720P |
|---|---|---|
| The modules, at load (load_hisilicon's sizes; vigild adds them up from `/proc/media-mem` when it starts) | hifb 8100 + 1620 + 1620 + 32 KiB, TDE 2672 (its 800x600 buffer), higo_log 52 | 14096 KiB |
| VO's tables and channels, IVE's queues | 140 KiB | 140 |
| VO's composed pictures | 3 (`HI_MPI_VO_SetDispBufLen`, was the driver's 4) x 1920x1080 SP420 | 9116 |
| Common pools (each block 2048 bytes more) | VPSS histograms 6 a group; 5 pictures an input (VI's, held by VPSS and the encoder), 2 sub-stream pictures an input (was 3); none for the decoders (was 3 720p pictures a camera, 12 for an NVR: never taken, their VPSS feeds VO's composed pictures) | 200 + 27040 + 2776 |
| VENC's registration pool | 4 KiB (was 768 KiB x 10, never a block taken) | 4 |
| An H.264 encoder (each input, each sub-stream) | stream buffer (3/4 of the pixels) and 12 KiB, context 12 KiB, its own pool of 2 pictures (`H264eVBSource=1`) | 4 x 3400 + 4 x 888 |
| An input's VPSS group | noise reduction 2 pictures and 1/8 of one (64-byte stride), "model buf" 164 KiB; CVBS: the de-interlacer, a luma plane | 4 x 2980 |
| The snapshot channel | the pixels, and 16 KiB | 916 |
| An IP camera's decoder (1080p) | vfmw once 736 KiB; context and buffers 332 KiB, `_Scd` a raw picture (smaller is refused), `_Vdh` the camera's references + 1 shown (`s32DisplayFrameNum`, was the driver's 2) + 1 decoded (1920x1088), `_StreamBuf` 5/4 of the pixels, its VPSS group's 164 KiB: 15260 KiB with 1 reference (was 18320). Costed with 1; a camera with more gets its decoder where the MMZ has room, else "no decoder" | |
| Margin | 2048 KiB | 2048 |
| **Total** | | **85408 KiB: 84 MB, Linux 44** |

What vigild took before (the same run, `mem=32M`): 89.6 of 96 MB; Linux
had 28 MB, and the OOM killer ended vigild twice.

Linux's least (`HI_DVR_OS_MIN_MB`, 42 MB): measured at the heaviest load,
an NVR's four decoded cameras with two RTSP clients and snapshots at
`mem=42M`: the kernel reserves 4.9 MB, 31.2 MB in use (vigild 19-21 MB;
the kernel's slab, the MPP modules and the other daemons 11.4 MB with the
caches dropped), some 4 MB of page cache for vigild's code: 40, and 2 to
spare. An analog mode takes less (vigild 9-13 MB at 4x720P).

The decoder opens three 1080p H.264 cameras at once: a fourth's
`VDEC_CreateChn` fails (`/dev/logmpp`: "valg alloc mmz buffer failed",
its stream buffer) with 18 MB of the MMZ free, while a fourth at 720p
opens. The Mode offers three 1080P cameras at most (`dec_px_s`); an NVR's
channels are not classed, and its four run where one is smaller.

The rows on a 128 MB board (media / Linux MB): 4x720P 84/44, 4x960H
63/65, 4xD1 57/71, 4x720N 57/71, 2x1080N 59/69, 2x720P + 2 IP 1080P
86/42, 4x960H + 1 IP 79/49, 2x960H + 2 IP 75/53, 4x720N or 4xD1 + 1 IP
73/55, 2x720N or 2xD1 + 2 IP 72/56, 2x1080N + 1 IP 75/53, 2 IP 56/72; an
NVR: 1 camera 41/87, 4 cameras 86/42, every camera at 1080p, and 8
cameras 64/64, one main stream and the others' sub-streams, an estimate:
five ran (the estimate before: 4x720P 64,
4x960H, 4xD1 and 4x720N 48, an NVR's four 80). Not offered: 4x1080N
(91) and 2x1080P (92) leave Linux less than its 42, as does 4x720P with
an IP camera (100). Not run: analog inputs 1080 lines high, costed with
their height aligned to 16 as the others are.

The split takes effect only where the saved `bootargs` pass
`mem=${osmem}` (OpenIPC's U-Boot does; a fixed `mem=` refuses the change).
`sdktype` (the load script's capture clock dividers and memory priorities)
stays as it is: the 4x720P run used its default (`8d1`), the other
formats' rates are no faster, and the SDK has no setting for two 1080P
inputs.

Platform notes:

- `libmpi.so` is glibc-built and vigild is musl: `libglibc-compat-static.a`
  and `libglibc-compat.so` (OpenIPC's glibc-compat, linked ahead of libc) provide the glibc ABI it expects, and
  its JPEG and audio libraries are linked by name.
- vigild is linked with 1 MiB thread stacks (`-z stack-size`): musl's
  default of 128 KiB is too small for the API's handlers.
- The decoders allocate their own picture pools; the common pools hold
  VPSS's histogram buffers, the analog inputs' pictures and VPSS's
  pictures for the tiles (above).
- VO has no per-channel aspect control: fit is the VO channel's
  rectangle, fill and zoom crop in VPSS.
- Do not open `/dev/fb0` from another process while vigild runs: closing
  it resets the layer.

**Zero channel and snapshots:** the [zero channel](../api.md#zero-channel)
shows the tiles' video under the UI, and a snapshot of a camera that
gives none itself is taken from its tile. Each is read back from its VO
channel (`HI_MPI_VO_GetChnFrame`: the picture VO shows there, which VPSS
has scaled to the tile and cropped for fill or a zoom, SP420 with V
before U), mapped uncached (this SDK's libmpi has no cached mapping) and
drawn at the tile's place on the screen (the margins taken off) by
`hi_pic.c`, as on hi3536dv100. Nothing is read while
no viewer is connected. A snapshot's still is at the tile's size, not
the camera's.

**The zero channel's video stream** (`zero_channel.stream`,
`hi3520dv200/hi_zero.c`): VO's writeback (WBC) of the device with the
mixer as its source (`VO_WBC_DATASOURCE_MIXER`: the video layer with the
hifb layers over it, the UI and the pointer), bound to VENC group 17
(`HI_MPI_SYS_Bind` from VOU device 0, channel 0), H.264 CBR; its access
units drained by `venc_reader.c`, nothing on the CPU but that. Measured:
`HI_MPI_VO_SetWbcAttr` refuses any size above 720x576 (`0xa00f8003` for
1280x720), so the stream is at most 720x576, and the encoder a width or
height that is not a multiple of 16 (`CreateChn 0xa0078003` for 720x404
and 712x400): `auto` is 720x400 for a 16:9 screen. A loop of
`HI_MPI_VO_WbcGetScreenFrame` and `HI_MPI_VENC_SendFrame` was tried
first: the get has no timeout on this MPP and stayed blocked after some
seconds (the thread in `VouGetWbcFrame`), holding up the stop; bound, it
runs. WBC is disabled before the device goes down for another output
mode and enabled after (the SDK's order); the stream ran on through 720p
and 1080p switches. Its media memory, measured at 720x400: 1080 KiB
(`h264e17_Str` 224, `_Ctx` 12, its pictures' `vb` 844 KiB; MMZ free went
from 11300 to 10220 KiB), WBC's two pictures being blocks of the common
pools already there; the Mode counts that figure when the stream is on
and not when it is off. 4x720P is 84 MB without it and 85 MB with it, so
on a board whose split was set without the stream it stays `over budget`
until the mode is applied again (85 MB video, 43 MB Linux).
**The JPEG encoder** (`hal_zero_jpeg`): a JPEG channel (group 18) set up
at the size asked, fed the zero channel's composed picture copied into a
private pool's block as SP420, V before U; `HI_MPI_VENC_SendFrame`
refuses (`0xa0078003`) a picture whose `u32TimeRef` does not move on.
Its picture and stream buffer (2.5 bytes a pixel: 2.2 MiB at 720p, 5 at
1080p) are not in the Mode's memory plan, so it is set up only when
`/proc/media-mem` says that leaves the plan's 2 MiB margin free; else the
Console encodes in software.

**HDMI sound** (`display.hdmi_volume`, `display.hdmi_mute`, the camera
heard): AO device 1, the one wired to the HDMI transmitter's I2S input
(AO device 0 is SIO 0, for a codec on the board; the firmware's load
script clocks AOP1 for this one), at 48 kHz, 16-bit stereo, I2S master,
8 frames of 1024 samples; the transmitter is set for I2S 48 kHz 16-bit 2
channels with the audio InfoFrame (`hi_display_hdmi_start`, shared with
hi3536dv100). AO takes the two channels as two buffers: the core's
interleaved PCM is split here. The volume is `HI_MPI_AO_SetVolume`, whole
dB from -81 to +6 on this SDK (its driver's check: -82 and +7 are
refused), 1..100 as (v - 100) / 2 dB. This AO has no mute call
(`HI_MPI_AO_SetMute` is not in its libmpi): muted, or at volume 0, the
frames go out as silence and the device keeps running.
`HI_MPI_AO_SendFrame` has no timeout on this SDK, only blocking or not: a
full buffer is tried again every 10 ms for up to a second, after which the
core reopens the output 10 s later.

**Talk from the recorder** ([api.md](../api.md#talk), the screen's talk
chip): the chip has one AI device, SIO 0's I2S receiver, and no audio
codec of its own, so an input needs one on the board. The codec its SDK
has a driver for is TI's TLV320AIC31 (`tlv_320aic31.ko`, which the
firmware ships in `/lib/modules/3.0.8/hisilicon` but does not load); the
driver registers `/dev/tlv320aic31` only when the chip answers on I2C,
so that device decides `hal_caps()->audio_in` (0 without it: no talk chip
on the screen; talking from a browser needs nothing of the platform).
Opening the input sets the codec up as on hi3536dv100
(`hi_tlv320aic31.c`, shared: reset, I2S, the codec an I2S slave at the
asked rate) and starts AI 0 as I2S master, mono 16-bit, 20 ms frames,
AI channel 0, the left slot, where the driver's reset routes IN1L and
IN2L. `HI_MPI_AI_GetFrame` has no timeout on this SDK: the read waits in
`select` on the channel's fd. A DVR board's NVP6114 puts its own inputs'
sound on SIO 0 as well; that is not read.

### Verified

2026-11-30, lab Hi3520DV200 NVR (no NVP6114), three RTSP cameras (H.264
1080p, two H.265 5 MP), 1080p monitor: `auto` to 1080p60, UI and CAM1's
video (decoder errors 0), the H.265 cameras shown as "No decoder", the
pointer, 720p and back while running, margins, Vivid. MMZ 60 of 128 MiB.
2026-12-01, a Xiongmai Hi3520DV200 DVR (NVP6134, a 720p AHD camera on
input 1; OpenIPC/vigil#29), the chip's reset and clock set by hand and
the chip set up by the vendor's `nvp6134_ex` (AHD 720P25, 2-mux 720P
ports, through its `/dev/nc_vdec`): all four inputs live at 1280x720
H.264 25 fps (`GET /api/v1/status`), the camera in CAM1's tile at its
shape at 1080p, its stream decoded from `rtsp://…/ch1/main`. That is all
that has run through the vendor's driver.
2026-12-02, the same board and camera (4x AHD 720P25 mode, one camera
on input 1), output 720p60: the zero channel's video stream at 720x400
H.264 15 fps 1536 kbit/s, `rtsp://…/ch0` decoded here with ffmpeg (121
pictures in 8 s) showing the monitor's picture with the UI (the tile
names, "No video", the clock, the icons); restarted at 640x352, 704x400
and 720x400 and refused at 720x404 with the reason, through output mode
switches 720p → 1080p → 720p; MMZ free 11.3 MB without it, 10.2 MB with
it. vigild's CPU without a viewer: 13.8 % of the core with the stream
off, 14.8 % with it on. The zero channel's pictures with one viewer (the
camera's tile moving): software JPEG 0.6 pictures a second, 750-840 ms
each, vigild at 57.5 %; with the JPEG encoder 1.4-1.9 a second, 260-390
ms each (the composition is most of it), vigild at 54.8 %: about a third
of the CPU per picture. The camera's tile in those pictures is noise
(both encoders: what `hal_display_grab` reads from VO for an analog
input), where the writeback stream shows it right: not looked into here.
2026-12-02, the same board and camera, vigil driving the chip itself
([afe.md](../afe.md#verified): its registers against the vendor
driver's) at 4x AHD 720P25, 2-mux, the vendor's module unloaded,
vigild from NFS (`scripts/hisilicon/hi3520dv200-board-test.sh`, every
check passed): the camera on HDMI, `rtsp://…/ch1/main` (1280x720) and
`rtsp://…/ch1/sub` (640x360, 25 fps, VENC 8 bound to VPSS group 32's
PRE0) decoded on a PC, inputs 2-4 "no signal", the snapshot from the
VENC JPEG channel (1280x720, about 235 KiB; 0.9 s for the first, which
creates the channel, then 80-280 ms in the log) with VI and the main
encoder at 25.0 fps across five snapshots. MMZ: 5.4 of 96 MiB free
(mem=32M), vigild's RSS 9.4 MiB, Linux's free memory 6.6 MiB with its
caches. Snapshots read back from
an analog input's tile (`?source=nvr`, VO's frame encoded here) are
colour noise and take 2.5 s: VO's frame of a VPSS group fed by VI is not
the SP420 that `hal_display_still` reads; not resolved. Not run on a
board: every format but AHD 720P25, analog inputs beside decoded
cameras, the memory split per mode, recording the inputs to a disk,
NVP6114 boards.
2026-12-02, the same board: an analog camera's picture in the chip
(`PUT /api/v1/channels/1/picture`, applied from the file at start too)
changed CAM1's RTSP picture and back; coax commands (`POST
/api/v1/channels/1/coax`, `hal_analog.h` through the AFE under the
signal thread's lock) went out but the camera showed no OSD menu, as
with the vendor's own module ([afe.md](../afe.md#coax-the-cameras-controls)).
Linux has about 28 MiB here and vigild about 10 MiB of it; with 1 MiB
free, the kernel's OOM killer twice ended vigild while RTSP clients and
`curl` came and went. Twice that day vigild also crashed while starting
(SIGSEGV in `lv_event_get_layer` called from the outline labels' draw
callback, its stack corrupt) and started fine once the page cache was
dropped; the cause is not known.
2026-12-02, the same board, the memory split per mode ("Memory split"
above): what each part takes measured in `/proc/media-mem`
and `/proc/umap/vb` at 4x720P, 4x960H, 4xD1, 4x720N, and with IP cameras
(two H.264 1080p RTSP cameras served from a PC, one and two reference
frames) at 2x720P + 1 and 2x960H + 2; the model matches every run to the
KiB. 4x720P applied through `PUT /api/v1/system/mode`: `osmem` 44M,
`mem=44M` after the reboot, MemTotal 40208 kB (was 28040), MMZ 84 MB with
75.6 MB in use (one sub-stream running, 720p output); vigild up for 10
minutes with RTSP clients on `ch1/main` and `ch1/sub` and a snapshot
every 30 s: its RSS steady at 9.2 MiB, Linux about 20 MiB free with its
caches, no OOM. 2x720P + an IP 1080P camera applied the same way:
`mem=47M`, MMZ 81 MB, the camera decoded on its tile and served at
`ch3/main`, 10 minutes the same, no OOM. Four RTSP cameras with no
analog input (`mem=42M`, MMZ 86 MB): three at 1080p and a 720p one (a
fourth at 1080p gets no decoder), 77040 KiB of the MMZ in use as the
model says, 10 minutes with RTSP clients on two of them and a snapshot
read back from the display every 30 s: decoder errors 0, vigild's RSS
18.6 MiB, no OOM. VO with three composed pictures
(`HI_MPI_VO_SetDispBufLen`) and VENC's 4 KiB registration pool ran
without a lost frame counted. The reboot vigild asks for did not complete
on this test set-up (`/etc` on NFS; the shutdown stops the network
first); the plug's power cycle did it.

In emulation (qemu-bench's `hi3520dv200` machine with its VOU model, the
SDK's modules; the machine has no decoder, VPSS or audio blocks, so no
camera's picture reaches VO there): the zero channel's reading of the
tiles was checked by feeding four VO channels test frames of four sizes
and colours with `HI_MPI_VO_SendFrame`, as VPSS would, and calling
`hal_display_grab` in a 2x2 layout: each came out at its tile, scaled,
with its colours (V before U), at 720p and at 1080p with 5 % margins
(the screen's part only). The writeback's size limit above was read from
the driver there. HDMI sound: with a NETIP camera with AAC 16 kHz sound
(`tests/netip_server.py --audio aac`) and `vigild -a 1`, AO device 1
opened at 48 kHz stereo at -10 dB (volume 80; -81 and +6 taken, -82 and
+7 refused), the transmitter reported its audio on, I2S, 48000 Hz with
the audio InfoFrame (`/proc/umap/hdmi`), and AO took its 8 frames and then
none, as the machine has no audio block to play them: the core gave the
output up after a second and opened it again every 10 s. Not verified on
a board: the sound itself, its level, and lip sync. Talk: the machine has
no codec, so `audio_in` is 0 and the screen offers no talk chip. With
`/dev/tlv320aic31` stood in by a link to `/dev/null`, the chip showed in
CAM1's full screen and T asked the codec for 16 kHz, then 8 kHz, both
refused ("Not a tty"), and the talk ended there. With the probe tool AI
device 0 opened as above and gave no frames (no audio block); disabling
it then failed busy (`0xa0158012`) in emulation, so an open retries after
switching a device left on off. Not verified on a board: the codec, the
input's level, AI's frames. Not verified on a board: frames from VPSS (their
format and strides), the cost of the uncached reads, and snapshots
(`hal_display_still`, which needs a decoder's frame).

### Build

The OpenIPC hi3520dv200 SDK toolchain (musl) carries the MPP headers and
libraries in `sdk/include` and `sdk/lib`. That includes
`libglibc-compat-static.a`: the vendor `libmpi.so` was built against
glibc, and this static shim supplies the `mmap` entry points it expects
from a musl process.

```sh
cmake -B build-hi3520 --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-musleabi- \
      -DVIGIL_PLATFORM=hi3520dv200 -DHI3520DV200_TOOLCHAIN_SDK=<toolchain>
cmake --build build-hi3520
```

`vigild` links `libmpi.so` dynamically, so the board needs the SDK's
shared libraries. The OpenIPC firmware for this SoC ships them.

## hi3521a (Hi3521A and Hi3520DV300)

**Experimental: nothing of it has run on a board.** It is cross-built,
and its NVR side has run in emulation ([Verified](#verified-2)).

The Hi3521A and the Hi3520DV300 are one die: one `SC_SYSID`
(0x3521A100), one SDK (`Hi3521A_SDK_V1.0.5.0`, Linux 3.10, no OSAL), one
kernel and module set (OpenIPC's `hi3521a_lite` and `hi3520dv300_lite`,
openhisilicon's `kernel/hi3521a.kbuild`). The data sheets (Brief Data
Sheets, Issue 04) differ in what is bonded and how fast it runs:

| | Hi3521A | Hi3520DV300 |
|---|---|---|
| CPU | Cortex-A7, 1.1 GHz | Cortex-A7, 800 MHz |
| Codec | H.264 (BP/MP/HP) and JPEG; **no H.265** | the same |
| Decoding | 5x1080p30 | 4x1080p30 |
| Encoding | 4x1080p30 + 4xCIF, or 8x720p30 + 8xCIF | 4x720p30 + 4xCIF, or 8x960H + 8xCIF |
| VI | four 8-bit BT.656 ports (2x720P a port at 148.5 MHz; 4x720P and 2x1080P at 297 MHz or dual edge) | two |
| Output | HDMI 1.4 + VGA (one source) + CVBS, 1080p60 | the same |

vigild cannot tell them apart, so the build says which one it is for
(`-DHI3521A_MODEL=hi3521a`, the default, or `hi3520dv300`); OpenIPC's
vigil package passes the board's model.

### How it is built into vigil

The MPP is hi3536dv100's generation: VO layers, decoder channels with
their own picture pools (`VBSource=1`, `HI_MPI_VDEC_SetChnVBCnt`), VPSS
group crops, channel-only VENC. So the HAL is the shared
`common/hal_hi_mpp.c`, the one hi3536dv100 uses, with
`hi3521a/hi_soc.h` for what differs:

- H.264 only: an H.265 camera's tile says "No decoder" (its sub-stream
  is H.264 on most cameras, and the core takes that one);
- HDMI and VGA together (`VO_INTF_HDMI | VO_INTF_VGA`), at the modes
  hi3536dv100 offers, `auto` from the monitor's EDID;
- `HI_MPI_HDMI_Init` takes its parameters (as on hi3520dv200; `hi_display.c`);
- the pointer on hifb's cursor layer, `/dev/fb2` (`GRAPHICS_LAYER_HC0`),
  bound to the HD device before it starts, as the SDK's `sample_hifb` does;
- up to 16 channels in the HAL's tables, the Mode deciding how many run.

The margins, picture presets (VO's CSC), the zero channel and the
snapshots read back from VO, HDMI sound on AO device 1 and talk through a
TLV320AIC31 are hi3536dv100's code unchanged.

**The SDK's userspace is uClibc-only** (`libmpi.so` needs `libc.so.0`),
and OpenIPC's image is glibc, so vigild links the static archives
(`libmpi.a`, `libhdmi.a`, `libjpeg.a` and the audio ones) into itself.
What `libmpi.a` takes from the C library links against glibc 2.38; the one
structure it lays out itself, `struct stat` (for `stat()` in VDEC and
VENC), is 88 bytes in both on ARM (its stack frame, read from the
disassembly). Its JPEG decoder's `setjmp` buffer would not be, but vigil
never decodes JPEG through VDEC.

### DVR: analog inputs

As on hi3520dv200 (`protocol: capture`, the Mode's rows), through vigil's
[analog front end](../afe.md#wiring-it-into-hi3521a) on `/dev/i2c-0`
(`src/platform/afe/afe_host.c`) and `hi3521a/hi3521a_pipe.c`, after the SDK's
`sample_vio` and `sample_venc`:

- **VI**: port k of the plan on VI device k (its byte of the bus:
  `0xFF << 8k`), 1-, 2- or 4-mux; in 2-mux the second input on channel
  4k+2 bound to way 1 (`SAMPLE_VI_MODE_8_720P`), in 1-mux channel 4k
  (`SAMPLE_VI_MODE_4_1080P`); two 1080P a port on both clock edges
  (`SAMPLE_VI_MODE_8_1080P`). The bus's bit order is found by trying.
- **VPSS**, a group per input (32 + the input): channel 0 at the
  picture's size for the main encoder and the snapshots, channel 1 at a
  quarter for the sub-stream (`record_sub`), channel 2 in auto mode for
  the tile. The group feeds the encoders, so its crop is never used: on an
  analog tile fill is fit and there is no digital zoom.
- **VENC**: an H.264 channel per input (2 Mbit/s at 720P, in proportion),
  a sub-stream channel, one JPEG channel bound for a picture at a time.
- **The Mode** (`hi3521a/hi3521a_plan.c`, `tests/test_hi3521a_plan.c`):
  the formats a plan exists for with every input on the model's ports
  (never fewer channels than the inputs; past the encoder the frame rate
  is capped: the AHB7004T-MH-V2's 8x1080N at 15 fps), the encoder and the
  decoder as the data sheets rate them, 720P and 1080P IP classes, up to
  sixteen IP cameras (the HAL's tables), each costed at its sub-stream
  (D1) and one at its main stream, since only one large tile or full
  screen decodes a main stream at a time: a Hi3520DV300 runs 16 IP 1080P
  (15 sub-streams and a main, 204 of its 249 Mpixel/s), or 8 analog
  inputs and 8 IP. The media memory per row is
  estimated from what vigild allocates (the SDK samples' pools, cut to six
  blocks an input since there is no SD output; their stream buffers, two
  bytes a pixel) and the decoders' pools (two references): 24 MB of base,
  15 bytes an analog pixel, 7 an IP pixel, in steps of 8 MB, the RAM 256 MB
  (Hi3521A) or 128 MB (Hi3520DV300) unless U-Boot's `totalmem` says.
  **None of these figures is measured.** The data sheets share one codec
  between encoding and decoding ("4x1080p encoding + 1x1080p decoding"),
  which the Mode's budgets do not express: a row with both at their most
  is offered and may not run.

**The decoder chips.** The SDK and OpenIPC's image support an NVP6124
(the demo board's, the default `ad_type`) or a Techpoint TP2823, and
boards carry the NVP6124B too; vigil's AFE drives all three
([afe.md](../afe.md#wiring-it-into-hi3521a)), from the SDK's own drivers
(the NVP6124B from Rockchip's), with the SDK samples' use of them: an
NVP6124's ports 3 and 4 to VI, 2-mux 720P at 148.5 MHz
(`SAMPLE_VI_MODE_8_720P`), 2-mux 1080P on both clock edges
(`SAMPLE_VI_MODE_8_1080P`, `VI_CLK_EDGE_DOUBLE`). The bus is `/dev/i2c-0`
in the one-message transfers HiSilicon's `i2c-hisilicon` driver takes
(8-bit addresses: 0x60-0x66, the TP2823's 0x88-0x8E). On images with
vigild, `load_hisilicon` no longer loads the vendor's `open_nvp6124` or
`open_tp2823`: two drivers on one chip's bank register would fight. A
board with another chip the AFE knows (NVP6134C, NVP6158C, NVP6114,
NVP19xx) on that bus gets the same DVR path. None of it has run on a
board.

### Build

```sh
cmake -B build-hi3521a --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-gnueabi- \
      -DVIGIL_PLATFORM=hi3521a -DHI3521A_SDK=<sdk root with mpp/include, mpp/lib>
#   or -DHI3521A_INCLUDE_DIR=<openhisilicon>/kernel/include/hi3521a
#      -DHI3521A_LIB_DIR=<the same SDK's static archives>
#   and -DHI3521A_MODEL=hi3520dv300 for that chip
cmake --build build-hi3521a
```

The toolchain is the one an OpenIPC `hi3521a_lite` build makes (glibc).
The board needs `open_vdec` loaded with `VBSource=1` (OpenIPC's
`load_hisilicon` does it when `/usr/bin/vigild` is there, on the branch
that adds vigil to these images).

### Verified

Nothing on a board: there is none here. In emulation, 2026-12-02:
qemu-bench's `hi3521a` machine (the vendor kernel, OpenIPC U-Boot, its VO,
HDMI transmitter and JPEG decoder models; VDEC is a register bank, and
there is no VI, VPSS, encoder or audio block), a `hi3521a_lite` image with
vigil (9344 KB `firmware.bin` of 15808 KB, the SDK's modules loaded by
`load_hisilicon`):

- vigild starts at boot (`S95vigil`) and draws the UI on HDMI: `auto` took
  1920x1080@60 from the model's EDID, the 1280x720 screen scaled into it,
  the pointer on the cursor layer (`/dev/fb2`); 1080p to 720p while
  running through the API, the UI and VO following. MMZ 30-34 MB in use.
- Two NETIP test cameras (`tests/netip_server.py`): the H.264 one got a
  decoder (`hi3521a: decoder 0: 640x360, 4 pictures, ~1 MiB`, VDEC
  channel 0 started in `/proc/umap/vdec`) and its tile; the H.265 one
  "No decoder". No picture reaches VO (the model does not decode).
- HDMI sound: AO device 1 at 48 kHz stereo, -10 dB; AO took its eight
  frames and no more (the machine has no audio block).
- With U-Boot's default `osmem` (32M, `mem=32M`) Linux ran out of
  memory with vigild and two cameras with sound (the guest stopped
  answering, its CPU in page reclaim); with `osmem=96M` it ran. The
  Mode's split sets `osmem` when a mode is applied; the image's default
  is too small for vigild with cameras.
- The analog chip, 2026-12-02 (a `hi3521a_lite` image with this vigil,
  `load_hisilicon` loading no vendor decoder driver; the machine's
  NVP6124B I2C model with its register trace on, `-global
  hisi-nvp6124b.trace=on`): vigild found it over `/dev/i2c-0` in
  i2c-hisilicon's transfers (`w 00 ff 00`, `r 00 f4 86`, `r 00 f5 00`:
  "hi3521a: analog decoder NVP6124B at 0x60 (rev 0): 4 inputs, 2 ports").
  The probe of the other six addresses took two minutes: each read of an
  absent device ends in the kernel driver's FIFO timeouts in the model
  (`hi_i2c_wait_rxfifo_notempty`); on silicon not measured. With
  `mode: {analog: 4, analog_format: 720p, ip: 0}` and four `capture`
  cameras the Mode was "4x720p" and the plan "inputs 1-4 AHD 720P25, 2-mux
  on 2 ports at 148500 kHz"; the model's trace shows Rockchip's NVP6124B
  set-up as the tables have it (the common tables, PLL 1:0x82 0x12, then
  per channel 0:0x30+ch 0x15, 0x81+ch 0x07, bank 9 0x64 0x18 ...) and the
  ports (0:0x56 0x10, 1:0x90 0x03, 0xC0 0x10, 0xC2 0x32, 0xCF/0xCD 0x43,
  0xCA 0xAE), then the status reads (0:0xB8, 0xD0+ch). The model keeps
  eight banks (`page & 7`): banks 9-0x0B land on 1-3 there, which is the
  model's, not the chip's. VI then counted no frame ("no frame either bit
  order"): the machine has no VI, and the pipeline retried.
- With TP2823 there is no model: host tests only.

Not run anywhere: decoding to the screen, the zero channel's and
snapshots' pictures, VGA, talk, the DVR path past the decoder chip's
registers (VI, VPSS, VENC, JPEG; the chip's set-up on a real chip), the
Mode's memory figures, the Hi3520DV300 build.

## hi3521dv100 (Hi3521DV100 and Hi3520DV400)

**Experimental: nothing of it has run on a board.** It is cross-built,
and its NVR side has run in emulation ([Verified](#verified-3)).

The Hi3521DV100 and the Hi3520DV400 are one die (ipctool tells them apart
by `SCSYSID0[31:24]`; the Hi3536CV100, an NVR, is a third variant, which
OpenIPC builds as its own family and this platform does not cover), one
SDK (`Hi3521DV100_SDK_V2.0.4.0`, Linux 3.18, OSAL), one kernel and module
set (OpenIPC's `hi3521dv100_lite` and `hi3520dv400_lite`, openhisilicon's
`kernel/hi3521dv100.kbuild`). No data sheet of either is at hand; what is
known comes from the SDK:

| | Hi3521DV100 | Hi3520DV400 |
|---|---|---|
| Codec | H.264 and H.265 encoding and decoding, JPEG (`hi_defines.h`: 4096x4096 for both) | the same |
| Decoding | 4x1080p30 (**estimate**) | 2x1080p30 (**estimate**) |
| Encoding | 4x1080p30 + 4xCIF (**estimate**: `sample_venc` runs four 1080P inputs) | 2x1080p30 + 2xCIF, or 4x1080N (**estimate**: the sample runs two) |
| VI | four 8-bit BT.656 devices (`VIU_MAX_DEV_NUM`, 16 channels) | two (`SAMPLE_COMM_VI_GetMaxDev`: half for any chip ID but `HI3521D_V100`) |
| Output | HDMI + VGA (one source, `DHD0`) + CVBS; a second HD device the samples put VGA on | the same |
| SDK demo board | 1 GB, one NVP6134 | 512 MB, one NVP6134 |

The build says which chip (`-DHI3521DV100_MODEL=hi3521dv100`, the
default, or `hi3520dv400`; OpenIPC's vigil package passes the board's
model). vigild logs it when the chip ID `HI_MPI_SYS_GetChipId` reports
does not match.

### How it is built into vigil

The SDK's MPP headers are hi3536dv100's, file for file, but for
`hi_defines.h`. So the HAL is the shared `common/hal_hi_mpp.c` with
`hi3521dv100/hi_soc.h`:

- H.264 and H.265 decoded, pictures up to 4096x4096 (the decoder's
  private pools, `VBSource=1`, as on hi3536dv100);
- HDMI and VGA together (`VO_INTF_HDMI | VO_INTF_VGA` on `DHD0`, as the
  SDK's `sample_vio` does), `auto` from the monitor's EDID;
- `HI_MPI_HDMI_Init` without parameters and `enDefaultMode`, no
  `bDoubleFrame` (hi3536dv100's, `hi_display.c`);
- the pointer on hifb's cursor layer `GRAPHICS_LAYER_HC0`, which is layer
  3 and `/dev/fb3` on this SDK, bound to the HD device before it starts;
  hifb must have video memory for it (`vram3_size`: OpenIPC's
  `load_hisilicon` gives it on a vigil image);
- HDMI sound on AO device 1 (`SAMPLE_AUDIO_INNER_HDMI_AO_DEV`), talk on AI
  device 0 through a TLV320AIC31 where there is one;
- up to 16 channels in the HAL's tables, the Mode deciding how many run.

**The SDK's userspace is glibc-built and OpenIPC's image is musl** (the
family's 3.18 kernel refuses the 4.9-built glibc toolchains), so the
link is hi3520dv200's: the shared `libmpi.so` family with OpenIPC's
`glibc-compat` (`libglibc-compat.so` first in load order for glibc's
88-byte `struct stat`, its static `mmap` shims exported from vigild).
The headers come from the SDK or openhisilicon
(`kernel/include/hi3521dv100`, the same files), **not** from the OpenIPC
toolchain's `sdk/include`, which carries an older SDK's (Hi3520D MPP V2)
headers next to this SDK's libraries; the CMake file refuses them.

### DVR: analog inputs

Through vigil's [analog front end](../afe.md#wiring-it-into-hi3521dv100) on
`/dev/i2c-0` (`src/platform/afe/afe_host.c`) and `hi3521dv100/hi3521dv100_pipe.c`,
hi3521a's steps with what this SDK's samples do differently:

- **VI**: port k of the plan on VI device k, its byte of the bus by the
  device's parity (`SAMPLE_COMM_VI_SetMask`: `0xFF000000` on an even
  device, `0x00FF0000` on an odd one); input s of the port on channel
  4k+s, every channel bound to its device and way (the samples bind
  channel 4k in 1-mux themselves). 148.5 MHz a port on one edge. The
  bus's bit order is found by trying.
- **VPSS**, a group per input (32 + the input), channels 0 (encoder,
  snapshots), 1 (sub-stream) and 2 (the tile), as on hi3521a: fill is fit
  and there is no digital zoom on an analog tile.
- **VENC**: H.264 per input (2 Mbit/s at 720P, in proportion; the chip
  encodes H.265 too, the recordings stay H.264 as on the other DVR SoCs),
  with this SDK's GOP attributes (normal P), a sub-stream channel, one
  JPEG channel bound for a picture at a time.
- **The Mode** (`hi3521dv100/hi3521dv100_plan.c`,
  `tests/test_hi3521dv100_plan.c`): the formats a plan exists for on the
  model's ports, the encoder and decoder figures above (**estimates**),
  720P and 1080P IP classes, eight IP cameras (four on the Hi3520DV400),
  the media memory as hi3521a's (24 MB of base, 15 bytes an analog pixel,
  7 an IP pixel, steps of 8 MB), the RAM 256 MB (Hi3521DV100) or 128 MB
  (Hi3520DV400) unless U-Boot's `totalmem` says (guesses at the boards
  sold). **None of these figures is measured.** One codec block encodes
  and decodes, which the Mode's separate budgets do not express.

The SDK's demo boards carry an NVP6134; its other decoder driver is a
Techpoint TP2823; the AFE drives both, on `/dev/i2c-0` in the transfers
the kernel's `i2c-hisilicon` takes (`afe_i2c_open_hisi`). With one
NVP6134 (two ports) four 1080P inputs have no plan at 148.5 MHz a port:
the Mode offers 4x1080N, 4x720P and 2x1080P. OpenIPC's `load_hisilicon`
loads no decoder chip module on this family, so the chip is vigild's.

### Build

```sh
cmake -B build-hi3521dv100 --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-musleabi- \
      -DVIGIL_PLATFORM=hi3521dv100 \
      -DHI3521DV100_INCLUDE_DIR=<openhisilicon>/kernel/include/hi3521dv100 \
      -DHI3521DV100_LIB_DIR=<toolchain>/sdk/lib
#   and -DHI3521DV100_MODEL=hi3520dv400 for that chip
cmake --build build-hi3521dv100
```

The toolchain is OpenIPC's `hi3521dv100` one (musl, 3.18 headers); its
`sdk/lib` has the SDK's shared libraries and `glibc-compat`. The board
needs `open_vdec` loaded with `VBSource=1` and hifb with `vram3_size` for
the cursor (OpenIPC's `load_hisilicon` does both when `/usr/bin/vigild`
is there, on the branch that adds vigil to these images).

### Verified

Nothing on a board: there is none here. In emulation, 2026-12-02:
qemu-bench's `hi3521dv100` machine (OpenIPC U-Boot, the family's 3.18
kernel, its VO, HDMI transmitter and JPEG decoder models; VDEC is a
register bank, and there is no VI, VPSS, encoder or audio block), a
`hi3521dv100_lite` image with vigil (9088 KB `firmware.bin` of 15808 KB,
the SDK's modules loaded by `load_hisilicon`, `open_vdec VBSource=1`,
hifb with the cursor layer's memory):

- vigild starts at boot (`S95vigil`), the SDK's glibc `libmpi.so` loaded
  through glibc-compat, and draws the UI on HDMI and VGA (`/proc/umap/vo`:
  device 0, VGA + HDMI): 1280x720@60 (the model gives no EDID), then
  1920x1080@60 through the API, the UI and VO following; the pointer on
  the cursor layer (`/dev/fb3`).
- Two NETIP test cameras (`tests/netip_server.py`): H.264 640x360 and
  H.265 1920x1080 both got a decoder (`/proc/umap/vdec`: channels 0 H264
  and 1 H265 started, `VBSource 1`, private pools of 4 and 3 pictures) and
  their tiles. The model does not decode: no picture reaches VPSS or VO.
  MMZ 41-48 MB in use.
- With U-Boot's default `osmem` (32M) the guest ran out of memory with
  vigild and the two cameras (no answer on the console or the API); with
  `osmem=96M` it ran. As on hi3521a, the Mode's split sets `osmem` when a
  mode is applied.
- The kernel's I2C driver (`i2c-hisilicon.c`) takes one message a
  transfer: the AFE's plain two-message register read was refused
  ("Unsupported this length: 1") and found no chip. With the i2c-hisilicon
  transport (`afe_i2c_open_hisi`, which this platform now uses) and the
  machine's NVP6124B placed at its real address (`-device
  hisi-nvp6124b,address=0x30`; the machine's default puts it at 7-bit
  0x60), vigild found it (`analog decoder NVP6124B at 0x60: 4 inputs, 2
  ports`), offered 4x1080N / 720P / 960H / 720N / D1 rows, alone and with
  IP cameras, and started in 4x720P with two common pools (39600 KiB).
  After that the chip stopped answering in the model (also to
  `afe_demo probe`), so no analog channel was opened: not understood.

Not run anywhere: decoding to the screen, the zero channel's and
snapshots' pictures, talk, HDMI sound with a camera's audio, the DVR path
past the probe (VI, VPSS, VENC, JPEG), the Mode's memory figures, the
Hi3520DV400 build (cross-built only).

## hi3536cv100 (NVR)

The Hi3521DV100's die with no VI: an NVR decoding network cameras (H.264
and H.265) into tiles on HDMI and VGA, up to 32 channels (the video layer
has 36, the decoders 64), as many as the Mode finds the RAM holds. Built
as the `hi3521dv100` platform's third model, with the shared HAL alone
(no capture, no AFE), its own `hi_soc.h` in `src/platform/hisilicon/hi3536cv100/`.

```sh
cmake -B build-3536c --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-musleabi- \
      -DCMAKE_SYSROOT=<firmware output>/staging \
      -DVIGIL_PLATFORM=hi3521dv100 -DHI3521DV100_MODEL=hi3536cv100 \
      -DHI3521DV100_INCLUDE_DIR=<openhisilicon>/kernel/include/hi3536cv100 \
      -DHI3521DV100_LIB_DIR=<the SDK's static libraries>
```

**The MPP.** Hi3536C_MPP_V1.0.4.0 (Hi3536CV100_SDK_V1.0.4.0, Linux
3.18, OSAL): the headers are Hi3521DV100's but for `hi_defines.h`
(`HICHIP HI3536C_V100`, checked by the build). Its libraries are
uClibc-built static archives (`libmpi.a`, `libhdmi.a`, `libjpeg.a`, the
audio ones), linked into the musl vigild. Of the C library calls they
make, two differ in ABI, and the build copies the archives with them
renamed to shims (`hi3536cv100/uclibc_abi.c`): `mmap` (uClibc's 32-bit
`off_t`; musl's mmap takes 64 bits, so the offset would be read from the
wrong words) and `stat` (uClibc's 88-byte struct, which musl's larger one
would overrun, in `mpi_vdec.o`). The time calls take musl's 32-bit-time
compatibility symbols; `sem_t`, `pthread_mutex_t`, `pthread_attr_t`,
`sigset_t`, `jmp_buf` and `FILE` are the same size or opaque. An audio
object asks for an executable stack: refused (`-z noexecstack`). The
audit is of Hi3536CV100_SDK_V1.0.4.0: the build lists what the archives
call outside themselves (`nm`) and stops when an SDK calls anything not
in it, to be checked before it links.

**The firmware** loads the modules with `load_hisilicon -i` (the
Hi3521DV100's list without VI), `open_vdec VBSource=1` and hifb's cursor
layer (`vram3`, `/dev/fb3`) when `/usr/bin/vigild` is there.

### Verified

In qemu-bench's `hi3536cv100` machine (`-global hisi-gmac.phy-addr=2`,
512 MiB, `mem=256M`), with OpenIPC's hi3536cv100_lite image and this
vigild: the 26 MPP modules load (`Hi3536C_MPP_V1.0.4.0 B040`), vigild
starts the display at 1280x720 on HDMI with the UI on hifb, offers the
Mode `32xip`, two NETIP cameras (H.264 and H.265, 640x360) come online
and their decoders decode (`/proc/umap/vdec`: no stream, size or format
error, pictures out). The machine has no VPSS: its group takes a picture
and never ends (`StartErr0`), so the decoders run out of pictures and
the tiles stay black there. Nothing has run on a board.

