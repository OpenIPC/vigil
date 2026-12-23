# Novatek

| | NA51068 | NA51103 |
|---|---|---|
| SoCs | NT98321, NT98323 (DVRs/NVRs) | NT98331, NT98332 (DVRs/NVRs) |
| Role | NVR: decodes network cameras; DVR: analog inputs live in their tiles on the boards in vigil's table (below) | NVR: decodes network cameras |
| `VIGIL_PLATFORM` | `novatek` | `novatek` |
| HDAL | the open libhdal built with `CHIPARCH=na51068` ([OpenIPC/opennovatek](https://github.com/OpenIPC/opennovatek), `libraries/hdal`), on the open kernel modules; or the NT9832x SDK's static `libhdal.a` (+ `libvos.a`) | the open libhdal (`CHIPARCH=na51103`), on the open kernel modules |
| On OpenIPC firmware | the `opennovatek` package (modules in `/lib/modules/<kernel>/novatek`, `load_novatek`, `libhdal.so.0`; the headers in staging `usr/include/hdal`): `nt98321_lite`, `nt98323_lite` | the same: `nt98331_lite`, `nt98332_lite`, and `nt98332-a64_lite` (AArch64 kernel and userspace) |
| C library | musl | musl |
| UI format | ARGB8888, per-pixel alpha; or ARGB1555, 1-bit alpha (`display.ui_format`) | ARGB8888, per-pixel alpha; or ARGB1555, 1-bit alpha (`display.ui_format`) |
| Status | **experimental**: run in emulation ([qemu-bench](https://github.com/OpenIPC/qemu-bench)'s `nt98321` machine, OpenIPC's `nt98321_lite` with the open kernel modules and the open libhdal: the display, decoding, snapshots, the Console, the analog inputs' live view) and on an NT98321 board (AHB8008R-LME-NVT: the analog inputs, each at its own camera's format) | **experimental**: run in emulation ([qemu-bench](https://github.com/OpenIPC/qemu-bench)'s `nt98332` machine, AArch32, the open kernel modules) and on an NT98332 board (NBD80N36RA-KL-V3, `nt98332-a64_lite`: the display, decoding, the zero channel's stream) |

As many channels as the recorder has (NA51103: all of them; NA51068: 32,
its display's inputs), decoded only while their tile is shown
(`dec_shown_only`). Channel *i* is three HDAL paths bound in the kernel:

    videodec IN(0,i) -> videoproc IN(i,0) OUT(i,0) -> videoout IN(0,i)

The decoder takes the camera's access units (`hd_videodec_send_list`); the
scaler writes the picture into the tile's rectangle of the display's video
plane (plane 0, YUV 4:2:0), fitted at the camera's display aspect ratio,
stretched over it, or covering it (`display.video_aspect`); the display
shows that window. The UI is the GUI plane above it (plane 1, `/dev/fb1`,
ARGB8888, or ARGB1555 [below](#the-ui-plane-at-16-bits-a-pixel)): tiles are pixels of
alpha 0. Where no picture is, the video plane is painted black.

At start vigild does what a board's own application does first: it lays
the memory pools out in the HDAL memory the kernel was given (asked of
`/dev/nvtmem0`, whose answer each family lays out its own way: NA51103's
`ddr_id`, `base`, `size` of eight pointer- and long-sized words each,
NA51068's `base`, `size` of eight 32-bit words; the size is in the
command, so a kernel refuses the other family's with ENOTTY, and vigild
asks in the layout of the family it was built for first; the decoders'
pools grow with that memory), then sets the
display up at one of LCD310's HDMI modes that DVR monitors take, as the
vendor's HDAL lists them (`HD_VIDEOOUT_HDMI_ID`) and the open libhdal and
flcd300 drive them: 1920x1080 at 60, 50 (VIC 31, 148.5 MHz), 30 and 25 Hz,
1280x720 at 60 and 50, 1024x768, 1280x1024 and 1440x900 at 60;
`display.output`'s mode, or with `auto` (or a mode not among those) the
UI's size (1280x720). LCD310 also has 1600x1200, 1680x1050, 1920x1200,
2560x1440 and 3840x2160 (30 and 25 Hz), and 1080p24, which vigil does not
offer. A mode of the planes' size (another refresh) is a new output timing
over the same planes (`HD_VIDEOOUT_PARAM_MODE`), switched at once, so the
Display page's "Keep this resolution?" works for it (an NT98321 at
1920x1080 between 60 and 50 Hz, `/proc/flcd300/lcdc_state` saying VIC 16
and 31). One of another size needs the planes laid out again: the first
vigild of a boot lays them out (`DEV_CONFIG`), a later one finds them set
up and keeps them ("display already set up (-10): kept"), so such a mode
is saved and taken at the next boot (`hal_display_set_mode`'s 1, the
Display page says so). Both front ends list the same modes (the API's
`platform.display_modes`). The UI keeps its size: the GUI
plane is the screen's and vigil scales the UI into it (bilinear, from a
copy of what LVGL drew), the tiles and the hardware cursor mapped from the
UI's coordinates; on a screen of another shape (1024x768) the UI is
stretched over all of it, no bars (the Console maps a click over the whole
picture); camera windows start and end on 4-pixel steps, as libhdal places
the scaler's output, so scaled tiles meet at their dividers. LCD310's own
input scaler widened the plane (then ARGB8888) but did
not heighten it (an NT98332 at 1920x1080). The scale (`src/platform/pic/px_scale.c`, shared)
takes each pixel's source position from tables made once per geometry:
a full 1280x720 to 1920x1080 frame takes 105 ms of an NT98321's CPU
(790 ms with the 64-bit division per pixel it had) and 37 ms of an
NT98332's (61 ms); on an NT98321 showing a 4x4 split the main thread went
from 18 to 25 % of a core to 5 %. HDAL's `hd_gfx_scale` was not tried:
the UI's copy would have to be in HDAL's memory, and where a tile's hole
meets the UI the colours are weighted by alpha, which a plain bilinear
filter does not do. NA51068's scaler shrinks a
picture 8 times at most: open_kflow_vpe refuses more (the vendor's takes
two passes through a working buffer nothing here sets up), and an
NT98321 left a recording's 2592x1944 main stream black in a 3x3 tile of
a 1280x720 screen ("scaling 2592x1944 to 432x240 is over 8x"). The
scaler is given the picture's middle instead, 8 times the window at
most, its edges cut.

### The UI plane at 16 bits a pixel

The full-screen GUI plane is the display's largest read from the DDR: in
ARGB8888 about 500 MB/s at 1080p60, against about 190 MB/s for the 4:2:0
video plane. Where the DDR is busy LCD310's line buffer runs dry and the
screen tears or VGA monitors lose sync: on an NT98332 at low DDR priority
with the CPU copying memory, 394 to 621 of 3000 10 ms windows had an
underrun with the plane in ARGB8888 and none with it at 16 bits a pixel.
So the plane can be ARGB1555 (`display.ui_format: argb1555`; the
default `argb8888`; Display, Output, *UI colours* on the screen and in the
web interface, shown only on Novatek, where `hal_caps()->ui_depth` says
what is in force): half the reads, half its pool (`DISP0_FB_POOL` 4080
KiB: 4 MiB more of the HDAL memory for what is laid out from what is left,
detection and the TV output), half the bytes a flush writes. LCD310 reads RGB565,
ARGB1555, RGB888, ARGB8888 and palettes, so ARGB1555 is its only 16-bit
format with per-pixel alpha; there is no ARGB4444.

LVGL still draws ARGB8888 (its NEON blends, the Console's pictures from
its flushes); the scale into the plane makes each pixel as it writes it
(`px_1555`). The colour is dithered to 5 bits a channel with a 4x4
ordered pattern: rounded, the menus' dark vertical gradient came out as
eight bands, some tinted where one channel stepped before another; the
pattern averages to the 8-bit colour, and black, white and the colours 5
bits hold exactly stay plain. The plane has one alpha bit, set to 0 and 255 (the driver's
`SET_ALPHA_ARGB1555`), so a pixel is the UI or the video, cut at half
alpha. Opaque UI (the menus, the chips and names over the tiles,
`ui_theme.h`) is unchanged but for the dither; where the scale mixes
the UI with a tile's hole the edge is cut straight; what is translucent
over a tile (the signal badge at 90 %, the reorder view's labels at 60
and 70 %) comes out opaque. The 20 to 40 % fills (detection zones, list
rows, graphs) are on the UI's own panels or pictures, blended by LVGL
before the cut. An ordered dither of the alpha is not used
either: it would punch holes into those badges and labels.

The setting is read when vigild starts (`hal_display_set_ui_depth`
before `hal_init`); hal_ui_nvtfb.c draws whichever format the driver
reports for `/dev/fb1`. The pools and the planes' memory are the first
vigild's of a boot (above): a start that asks for ARGB8888 after a 16-bit
one this boot finds the GUI pool (or the plane's buffer, `smem_len`) too
small for it and keeps ARGB1555 until a reboot, rather than failing or a
plane the driver would turn off; from ARGB8888 to ARGB1555 takes at the
next start. So the UIs say "in force after a
reboot".

On an NT98321 (AHB8008R-LME-NVT, 1080p60 over HDMI and VGA, 10 network
cameras in a 4x4 split, the DDR 55 to 80 % busy in these samples) the LCD's DMA channel
read 359 MB/s instead of 566 (the arbiter's monitor on channel 10, 10 s
samples); vigild's CPU and memory were the same. Its LCD310 underruns did
not change: 11-minute runs of the underrun bit polled every 20 ms had it
in 210 and 364 polls with the plane in ARGB8888, 227, 300 and 267
in ARGB1555, in each case isolated 20-40 ms events every 4 to 6 s. The
plane's bandwidth is not what starves this chip's display; a plane
narrowed to 1280 pixels had not changed them either.

**The display's frames.** The video plane is not one buffer: vpd turns
through several frames of the plane's size, every frame-sized slot of
the `DISP0_IN` pool from its start (six at 720p in qemu-bench, 13 at
1080p on an NT98321), the scaler writing each window into each. vigild
maps the pool once, uncached, paints black into every slot where a window
was and no window is now (not over another channel's window, which would
show black until its next picture), once the windows have moved and again
200 ms, 500 ms, 1 s and 2 s later (a picture already on its way still
comes out at the old rectangle), and reads the windows back from it. The
painting is not what takes time: on an NT98321 it writes about 1 GB/s
through the uncached mapping, 3-10 ms for a quarter of the screen in all
13 frames.

**Moving the windows.** A running path takes new rectangles only when it
is started again, and each start makes libhdal build and apply the whole
display graph anew (`vpd: apply Video_1 version N` in the kernel's log,
10-20 ms each on an NT98321). A layout change places the tiles one call
at a time; vigild sets each channel's rectangles and starts the paths of
every channel placed together, as lists (`hd_videoproc_start_list`,
`hd_videoout_start_list`: one apply each), once no tile has come for 4 ms.
Started one by one (two starts per tile, in channel order), a change
from the 4x4 split to full screen on an NT98321 was 27 applies over
250-300 ms and the way back 17 over 130-170 ms, the tiles leaving or
coming one after the other; together it is 7-9 applies over 50-115 ms,
the rest being the decoders that change streams.

**The decoder's largest picture** is the decoder driver's, which the
board's loader sets (`h26xd_max_width`, `h26xd_max_height` of
`open_h26xdec` or the vendor's `h26xdec`, read from `/sys/module`; vigild
logs "the decoder takes up to WxH"): 2560x1440 on an AHB8008R-LME-NVT's
OpenIPC firmware. A larger picture is refused by the driver picture by
picture (`h26xdec: job N: 2688x1520 does not fit`) after the decoder was
made without an error, so a camera maximized on its 4 MP, 5 MP or 8 MP
main stream showed black. vigild now opens no decoder over that size, and
a camera whose main stream is larger shows its sub-stream at every tile
size, enlarged in full screen (logged once: "its main stream ... is over
the decoder's").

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

**Sound** (`nvt_audio.c`): the camera heard (the live view's speaker)
plays on every playback device the board has, the same PCM on each, as
16-bit mono at the device's own rate, the volume applied as a gain. The
core hands it mono at the rate `hal_audio_pick` chooses: the camera's
own where a device plays at it, else the fastest device's; what a device
at another rate needs is converted here, once a rate. A stock camera's
8 kHz G.711 is not converted at all on NA51068 (both devices take 8 kHz;
the engine multiplies HDMI's x6), and on NA51103 only for HDMI (x6 here,
the line out taking it as it comes); a 48 kHz camera goes to NA51103's
HDMI as it comes and is decimated for the line out. With an 8 kHz
camera the audio thread took 4.3 % of an NT98321's core when the core
converted to 48 kHz stereo and back, 1.4 % since; on the NT98332 4.0-4.5 %
and 2.3-2.5 %.

- NA51068: `/dev/nvt_audev` (open_kflow_audio). The engine is set up with
  the board's own slots (`AU_DEV_GET_DRV_CONFIG`, then
  `AU_DEV_INIT_DSP`) and PCM goes in by `write()` after
  `AU_DEV_SET_PLAYBACK_CH`. Both devices take the record rate (8 kHz):
  SSP6, the HDMI transmitter's (the engine multiplies it x6), paces the
  writer, held 120 ms ahead of the clock; SSP1, the analog decoders' TDM
  port, plays on their DAC, the board's line out. Its chips' audio is set
  up for it (`afe_host_audio_out`: the vendor driver's
  `nvp6168_audio_init` / `nvp6158_audio_init` sequence, record master at
  8 kHz, playback slave, the DAC playing the playback input).
- NA51103: HDAL's audioout (`hd_audioout_push_in_buf`, 40 ms jobs from
  blocks of the user pool: ms refuses `hd_common_mem_alloc`'s buffers)
  on the TX devices `/proc/videograph/kflow_audioio/vg_info` lists: DAI5,
  HDMI, at 48 kHz, and DAI0, I2S at 8 kHz, which on the Xiongmai NVRs
  feeds the ES8310 codec behind the line out jack (set up once through
  open_XmEs8310's `XM_ES8310_INIT`, as the stock application does).
- The two outputs fail apart: one that errors, or takes nothing for a
  second, is left out (logged), the other plays on and paces the writer;
  it is opened again every 10 s and is back once it took 1.2 s of sound in
  3 s (more than a ring holds: `nvt_audio_pcm.h`). Only with none left is
  the output closed and opened again as a whole.
- HDMI: the television hears it with an open nvt_hdmi20 that sends audio
  packets (OpenIPC/opennovatek#41: to an HDMI sink whose EDID takes 48 kHz
  stereo, vigil's mono on both channels); with an older one the HDMI
  devices play into the transmitter and the sink gets nothing. The line
  outs do not need it.

Run on boards: an NT98321 (AHB8008R-LME-NVT, two NVP6168Cs) and an
NT98332 NVR: the speaker offered on cameras with sound, the PCM played
on both devices at the cameras' rate (`/proc/dsp/dsp_dump_ssp_status`,
`/proc/nvt_audio/dump_ch_cfg`), the decoders' audio registers read back
as set. Not listened to: nothing was plugged into a line out.

Not yet:

- **Talk from the recorder** (`hd_audiocap_*` with `pull_out_buf`): not
  written.
- **Analog inputs of NA51103 DVRs** (the AHB80N04R-MH-V3's AHD inputs):
  not written. On NA51068 the first part is (below); the rest of its plan
  is still to do.

## Analog inputs on NA51068 DVRs

Written: the decoder chips, the capture host, each input live in its
channel's tile, and each input's main encoder, for every input of the
Mode in force (Operation > Mode). Run in qemu-bench only (Verified,
below). Not yet: recording checked end to end, the sub-streams and the
inputs' JPEG, the Mode's budgets (see "Still to do").

**The decoder chips** are vigil's own front end (`src/platform/afe`,
through `afe_host.c` as on HiSilicon: probe, init, the Mode's plan
`afe_plan` / `afe_plan_apply`, the signal thread with `afe_detect` and
`afe_video_loss`, coax and the picture adjustments), its register values
generated from the vendor drivers and datasheets (`docs/afe.md`), none
written here. The bus follows the chip family named by the device tree's
`/nvt_info/BIN_NAME`: I2C 1 (`/dev/i2c-1`) on NT98321 boards (`FW98321A`),
I2C 0 on NT98323 ones (`FW98323A`), what Xiongmai's per-chip `fvideo`
builds open. OpenIPC/opennovatek's `open_fvideo` gives the chips their
27 MHz clock and takes them out of reset; it must be loaded before vigild
(with i2c-dev; the image's kernel has it built in).

**The board table** (`nvt_cap.c`, `k_boards`): which chip port reaches
which of the SoC's BT.656 pads (XCAP0..3), per board, matched by the chip
family and the number of decoder chips that answer. Its rows come from the
board's own firmware, read, never guessed:

| Board | Chips | Ports to pads | VI clock | BNC order |
|---|---|---|---|---|
| AHB80N04R-MH (NT98321) | one NVP6158C at 0x60 | its port 1 (vigil's NVP6158C port 0) on XCAP 0, port 2 on XCAP 1 | inverted | the chip's |
| AHB80N16T-LM-V2 (NT98323) | four NVP6158C at 0x60..0x66 | chip *k*'s port 1 on XCAP *k* | driver's | the chips' |
| AHB8008R-LME-NVT (NT98321) | two NVP6168C at 0x60, 0x62 | chip *k*'s port B (vigil's port 0) 4-mux on both edges on XCAP *k*, each edge on a VI of its own (VI *k* rising, VI *k*+2 falling) | delay measured (row) | BNC 1-4 = chip 0's channels 2, 3, 0, 1; BNC 5-8 chip 1's |

The first two read from the boards' stock applications running under qemu-bench
(the decoders' bank 1 `0xC0..0xCD`, the capture block's `VI_CTRL`, TOP
`0xC0` and VCAP `0x647C`: qemu-bench's `docs/novatek.md`, "AHD capture"),
not on a board. The AHB88N04R-LM (one NVP6158C, port 1 4-mux on XCAP 0)
is not in the table: it is the MH's chip family with the MH's chip count,
and nothing vigil reads at run time tells the two apart yet (both trees
say `Novatek NA51068`). A board that is not in the table, or whose chips
do not answer, is an NVR: vigild logs how many decoders it found on which
bus and that their wiring is not known. The AHB8008R-LME-NVT's row is the
stock application's wiring read under qemu-bench, its clock delays
measured on the board, and its BNC order the stock firmware's (CAM *n*
is BNC *n*: a camera on BNC 3, chip 0's channel 0, shows on CAM3).
Each NVP6168C's port 2 (the one vigil leaves unused) shares the next pad
with the other chip's port B: only the port a plan uses is driven (bank 1
`0xCA` = 0x22, as the stock application leaves it), else chip 0's port 2
fights chip 1's port B on XCAP 1 and chip 1's inputs get no frame.

To add a board, from its stock firmware (its application's register
writes, its device tree): the chip family (`BIN_NAME`), the decoder chips
and their addresses on the family's bus, which decoder port drives which
XCAP pad (bank 1 `0xCA`, `0xC0 + 2 * port` and the capture block's input
mux), whether the VI's clock is inverted, and how its BNC connectors are
numbered against the chips' inputs where that is not the chips' own order
(`afe_dev_t.inmap`, the row's `inmap`).

**The capture host**, as a board's module_init sets it up (the open
libhdal's `tools/hdal-cap.c`, `init_capture()`), once for the Mode at the
first analog input's start: `INIT_HOST` with one VI per pad used (VI *v*
on its own pad XCAP *v*, its mode 1, 2 or 4 channels from the plan's port
multiplexing), `REGISTER_VI` (BT.656; the time division: 1CH_BYPASS,
2CH_MUX, 2CH_DUALEDGE for a 2-mux port at 297 MB/s, the NVP6158's
2MUX_FHD and the MH's application, 4CH_MUX; the channel id in the EAV/SAV
codes for more than one input, the MH's `VI_CTRL` [7:6]; the latch edge),
`VI_VPORT` `CLK_INV` where the board's row says, then per time slot
`VI_CH_PARAM` `VCH_ID` = vigil's input (videocap device *n* is input *n*,
the board's BNC *n* through the row's order; in the 2-channel modes a
VI's channels are 0 and 2) and `VI_CH_NORM` at that input's own picture
(below). VIs and a host left by an earlier run are taken down first:
open_vcap316 keeps them registered and refuses them again.

**Each input its own format**, as the stock firmware: in a Mode whose
ports the decoders run in mixed slots (8x1080N on the AHB8008R-LME-NVT:
4-mux, both edges, 74.25 MHz a slot) each input is set to its camera's
format, any kind, up to the Mode's size (`afe_fit`, docs/afe.md): a
1080P camera halved (960x1080), a 720P one whole (1280x720), a CVBS one
at 960x576 interlaced (sampled four times over by the chip and halved
on its slot: a line of 1920 samples, which the VI channel takes 2 to 1,
`horiz_dup` 2X_OVS, as the vendor's norms for that mode). Each VI
channel's `VI_CH_NORM` is that input's picture at the host's set-up, and
again when its camera changes (another plugged in, one turned on or
unplugged: afe_host's signal thread, `nvt_on_input`); a thread then makes
the input's live view and encoder again at the new size (the channel's
stream restarts with it, as a camera's does on a new size). An input
without a camera keeps the Mode's format, whose frames (the decoder's
background) the capture takes. A camera the chip cannot name on the
format its channel has (CVBS on a channel set to AHD) puts the channel
in the chip's no-video mode after 3 s, where the classifier reads any
kind; a kind asked for (`cameras[].signal`) is set as asked, with no
detection. The media memory is the Mode's: no input's picture is larger
than the Mode's in pixels.

**The lines**, as the open libhdal builds them:

    videocap OUT(in,0) -> videoproc IN(ch,0) OUT(ch,0) -> videoout IN(0,ch)
    videocap OUT(in,1) -> videoenc IN(0,8+in)

The live view is a decoded channel's line with the capture in the
decoder's place: the same `place()` window, crop (digital zoom), black
where a window was, snapshots and the Console reading the window back. An
analog input fills its tile (as the stock firmwares show it, and as on
HiSilicon): its picture is the decoder chip's (1080N half its width),
whose shape says nothing a tile should keep. Playback borrowing the
channel parks the input until its decoder closes. The main stream is
H.264 at the input's picture (2048 kbit/s at 1280x720, scaled by pixels;
a keyframe every 2 s), polled (`poll_list`) and copied out (`recv_list`)
by a thread per input into `hal_cap_cb`; path 1, since the capture's paths
alternate its two DMAs. `hal_cap_status` / `hal_cap_signal` are the
decoder chip's.

**The media memory**: with analog inputs in the Mode, `pools_init()`
first lays out what they need (per input: 4 capture pictures for the live
view in `DISP0_CAP_OUT`, 3 for the encoder in `ENC_CAP_OUT`, the
bitstream buffer in `ENC_OUT`, and reference frames added to `ENC_REF`,
about 7 bytes a pixel, hdal-cap's 6 MiB for one 1280x720 H.264 encoder),
then grows the decoders' and the planes' pools into what is left.

**The Mode** (`hal_mode.h`): the board's inputs, the formats a plan on
its wired ports takes (on the MH: D1, 960H, 720N, 720P, 1080N, 1080P),
hybrid rows with IP cameras beside them. Every input is used in every
analog row (chmode's rule); the encoder's rate is not counted yet. A
Mode's class is each input's budget, not its format: in one with slots
(720N, 1080N, and the reduced-rate classes below) the cameras' own
formats mix; in D1, 960H and 720P (no slots) every input takes the class,
its kind its own.

**Reduced-rate classes** (`afe_plan_reduced`, docs/afe.md "Plans"): a
class whose real-time format fits no slot of the board's ports is planned
at its cameras' reduced rate, every input kept, and the Mode shows that
rate (`hal_mode_budget_t.analog_fps`). On the AHB8008R-LME-NVT (each
NVP6168C's port B 4-mux at 297 MB/s: four 74.25 MHz slots) the Mode now
offers, besides 1080N, 720P, 960H and 720N at 25 fps:

| row | the plan's input | each slot | fps shown |
|---|---|---|---|
| 8x5M-N | AHD 5M12.5, halved (1296x1944) | 148.5 MB/s halved | 12 (12.5) |
| 8x1080P | AHD 1080P12.5 (NTSC 15), whole (1920x1080) | 74.25 MB/s whole | 12 (12.5) |
| 8x4M-N | AHD 4M15, halved (1280x1440) | 148.5 halved | 15 |
| 8x3M-N | AHD 3M18, halved (1024x1536) | 148.5 halved | 18 |

Each input still runs at its camera's format, fitted to its slot: in
8x1080P a 1080P12.5 camera whole, a 1080P25 one halved (1080N), 720P
whole, CVBS four times over. A camera at its other rate fills the slot
better (a 1080P25 one at 12.5 fps is whole in 8x1080P and 5M-N; a 5M20 one
fits no slot at all) is asked for it over the coax (A-CP's RT/NRT command,
`afe_coax_rate`), once while it is plugged in, as the stock application
switches AHD cameras ("2M RT to NRT", "3M 4M 5M RT to NRT" in its log
strings). The pools for these pictures: the live view takes a picture
over 1080N's at half its width (the capture scales it; what a tile
shows), the encoder whole with one capture frame fewer, its references a
frame each (the SDK's `DVR_8CH_max` layout: 3244 KiB ENC_REF blocks for
1080P); with the live view at full width and the encoder's pools as
1080N's, eight 1080P pictures needed 460 MB of the board's 382 MB of
HDAL memory. The Mode checks each row's pools against the HDAL memory
(`mmz_kb`: the pools at their least, the decoders' at x1), so a row that
does not fit is not offered and a file's mode that does not fit falls back
to the default instead of failing at start.

**What the stock firmware offers.** Xiongmai's AHB80N DVR application
(the V3 boards' image read here: AHB80N04R-MH-V3, AHB80N08R-LM-V3, NVP6158C
and NVP6168C among its decoders) keeps its mode as `Analog-n<class>Chn`
counts in `/mnt/mtd/Config/HvrMode` (classes 12M, 4K, 5M, 4K_N, 4M, 3M,
5M_N, WUXGA, 4M_N, 1080P, 3M_N, 960P, 1080N, 720P, WSVGA, 960H, 720N, D1,
HD1, CIF) and its rows per product in `LIBXMCAP_ProductCfg.json`
(XMFV1001: a rotate per byte, no key). For the 8-input LM-V3 that file
has 8x1080N (alone or with IP cameras: its `mode2`, 4MUX_DUAL_EDGE,
pictures 1080N, 720P, 960H, D1) and 4x5M-N (`mode1`, 2MUX_DUAL_EDGE,
pictures 5MN, 4MN, 3MN, 1080P): 5M-N, 4M-N, 3M-N and 1080P on half the
inputs at full rate, 2-mux. vigil never offers fewer channels than inputs:
it runs all eight at the cameras' reduced rate instead. The application
has the NVP6168's AHD20_1080P_12_5P_EX / _15P_EX formats and the RT/NRT
switching named above. Run under qemu-bench as the AHB80N08R-LME (Sofia
model 0xF0, two NVP6168C) with a 5M-N mode in `HvrMode`, it set both
chips' port B 4-mux with every slot halved (bank 1 0xC2/0xC3 = 0x98/0xBA,
0xC8/0xC9 = 0x88, 0xCA = 0x22): all eight inputs at 5M-N in 74.25 MHz
slots, the plan vigil makes for 8x5M-N. The LME's own product rows (the
menu's full list) were not read.

**Still to do**, in order: (3) recording through `hal_cap_start`'s access
units checked end to end (written, but not run: qemu-bench here codes
filler pictures, below); (4) `hal_cap_sub_start` (a second path through a
videoproc at a quarter) and `hal_cap_jpeg` (a JPEG path of the same
capture); (5) the Mode table's encoder budget for NA51068 (its pixels a
second; the media memory per mode is counted now, which rows ran on a
board).

## TV out (CVBS)

NVRs and DVRs of both families have a second display controller, LCD210
(HDAL videoout device 1), behind the TV encoder (open_nvt_tve100) and its
composite DAC. `nvt_tv.c` mirrors the HDMI/VGA screen onto it, as the
stock Apps do: LCD310 writes its desktop back, scaled by its second output
scaler to 720x576 (PAL) or 720x480 (NTSC), into a ring of three 4:2:2
buffers, and LCD210's video plane follows the ring (`SET_WBADDR_EX` on both
controllers). `display.tv_standard` (off: the default, pal, ntsc) and
`display.tv_margin` (the write-back's own margins, black round the picture)
are on Display > Output where the board has the controller and the memory:
about 4.5 MB of HDAL's user pool (the ring and LCD210's planes), set aside
at start from what the other pools leave, as detection's is.

The zero channel's write-back jobs borrow the same write-back; the driver
puts the ring back after each, so the TV may stutter while a browser
watches the zero channel.

The ring's memory, like the detection model's, is a block of HDAL's user
pool (`hd_common_mem_alloc`), which the kernel keeps until it is freed: a
vigild that did not end cleanly (killed by the init script's stop, the
OOM killer, a crash) left both taken until a reboot, and the next vigild
had no room for either ("TV out: no 4579328 bytes of HDAL memory", the
model not loaded; seen on an NT98321, the TV dark). vigild now writes its
blocks down in `/var/run/vigild.hdal-blocks` and the next one frees what
is still listed before it allocates (`nvt_mem.c`).

TV out is off by default. On NA51103 (an NBD80N36RA-KL-V3, NT98332) the VGA
DAC loses the picture while LCD310's second output scaler runs: with the
TV copy on, VGA shows one flat level (the sync stays) and comes back as soon
as the copy stops; the zero channel's write-back jobs blank it the same way
while they run. HDMI is not affected. Choosing PAL or NTSC on such a board
gives the TV the picture and takes it from VGA.

On NA51068 (an AHB8008R-LME-NVT, NT98321) the TV shows the screen, VGA
beside it: checked with the box's CVBS out looped back to its BNC 1, CAM1
then showing the screen with itself in its tile. That needs the open
modules' LCD310 write-back as NA51068's vendor sets it up (the line
buffer split between the planes, 10-bit scaler steps) and
open_nvt_tve100 taking its clock by name and, as this chip's e-fuse has
no valid CVBS trim, giving the composite DAC the block's reset trim
(0xf0): with NA51103's default (0x20) the output carried sync and no
picture, black on the loopback.

Not checked yet:

- NA51103 (an NT98332): LCD210 runs PAL at 720x576 and both controllers'
  ring counters move, but that board has no CVBS connector, and whether
  the buffers hold the picture was not checked.

## The hardware cursor

LCD310's cursor plane (64x64, 4 bits a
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

On NA51068 vigil does not use the cursor plane: vigil draws the pointer
in the UI plane instead (`nvt_hw_cursor`). On an NT98321
(AHB8008R-LME-NVT, VGA monitor, opennovatek's driver) the cursor was
set up as the vendor's NA51068 `flcd300-pip` sets it: `0x700` on at
the pointer's place, the arrow at `0xE000` and its two colours at
`0x704`, read back with `devmem`. Its owner saw no pointer on the
monitor. Nor is it in LCD310's write-back, which the CVBS TV out shows.
Drawn with the UI, the arrow is in the write-back (a dump of it at
720x576 shows it); the CVBS TV out itself has not been watched on a
monitor.

## A keyframe decoded on the side

`hal_dec_still` (a snapshot at the main stream's size while the tile
decodes the sub-stream, `source=nvr`; a Day summary tile's picture of a
recording, `docs/recording.md`) is `nvt_still` in `nvt_detect.c`, the
plates' keyframe decoder's way on resources of its own, taken for the one
keyframe and given back before it returns:

- a decoder path after the display's (detection's range), opened by user
  push for the keyframe's codec and size with one picture;
- user-pool blocks: the bitstream (the keyframe and a quarter more, in
  MiB), the decoded picture, and a plain 4:2:0 picture of the stream's
  size. They are counted in detection's room (with the plates' keyframe
  decoder's share kept) where pools_init set one aside; refused, with
  how much is free, when detection's channels hold it. With no room set
  aside, the user pool's own part, and a block it does not have is
  refused;
- the decoder puts its picture out tiled (`HD_VIDEO_PXLFMT_YUV420_MB2`
  on an NT98332), which the CPU cannot read as rows. A videoproc device
  of its own (123) writes it out plain at its size, read through an
  uncached mapping (a cached alias of a hardware-written block was once
  followed by the board resetting: Recorder detection, the motion
  measure), each chroma row copied whole before it is split: byte reads
  of uncached memory took 869 ms for a 4K picture, row copies 160 ms.

Run on an NT98332 (the user's eleven cameras, vigild from `/tmp`):
`GET /api/v1/channels/<n>/snapshot.jpg?source=nvr` gave the main
stream's picture at its own size for every camera tried, H.265 from
1920x1080 to 3840x2160 ("novatek: still: H.265 3840x2160 decoded on path
38, untiled by the scaler in 45 ms, read in 160"; 17 ms and 113 at
2592x1944, 23 and 58 at 1080p), the pictures right in colour and shape;
thirty in a row on four cameras, all 200, nothing left behind. No
recording disk was there, so a Day summary tile was not tried on the
board (the same call). NA51068 builds it and has not run it.

## B-frames

The decoder gives the pictures of a stream with B-frames (cameras do not
send them, HLS nearly always has them) out in the order they are shown, so
its paths stay bound to the display. The pictures waiting for their turn
take buffers besides the references: with the references' count alone it
stopped after five pictures of a stream with four references, the tile
black. `dec_make` adds as many as the SPS says may wait, and one. The
Mode's layout, made before any stream is seen, counts three pictures a
decoder and an eighth more in all: the additional ones come out of that
eighth and of what other decoders leave, and a decoder that finds no room
is logged ("decoder memory") and its tile stays without a picture. On an
NT98332 an H.265 clip of 1280x720 at 25 fps with three B-frames in a row
and its frame numbers drawn in, read off the zero channel: none of 90
readings went back.

**H.264 needs a newer `open_h26xdec`, `open_kflow_vpe` and `open_kdrv_vpe`
than opennovatek `d49ee93`** on NA51103: with those, the pictures between
keyframes come out as the keyframe again, with or without B-frames, and at
full screen red and blue are exchanged. With the fixed modules four H.264
clips of 1280x720 (B-frames with both direct modes, several slices and
references, scaling lists) match a software decoder's pictures on an
NT98332. NA51068 has not been checked.

## Decoder throughput (the Mode's rates)

Measured on 2026-12-19 with nvt_decbench (an HDAL decoder -> videoproc ->
videoout line a channel, as `dec_make`; synthetic H.264 and H.265
streams), vigild stopped:

| | NA51103 (NT98332) | NA51068 (NT98321) |
|---|---|---|
| engine, H.265 | ~550-640 Mpx/s at 90 % busy; a picture ~0.1 ms + 1.55 ms a megapixel | ~580 Mpx/s (1.72 ms a megapixel) |
| engine, H.264 | ~500 Mpx/s (1.8 ms a megapixel) | ~465 Mpx/s (2.17 ms a megapixel) |
| decoder sessions (`max_total_cam_ch`) | 64 | 20 |
| scaler | never the first limit | ~450 Mpx/s of input, ~1 ms a job |
| many tiles | 32 D1 tiles at 25 fps keep up (800 pictures/s, engine 62 % busy), 36 do not | 16 IP tiles and 4 detection channels fill the 20 sessions |
| memory bus | 68-81 % busy at the decoder's peak | 92-98 % at the decoder's peak |

The display scales every tile at its 30 Hz tick whatever the camera
sends: the kernel's scheduler (opennovatek's `gs`, `sched_tick`) repeats a
window's last picture into each new display frame, since the video plane's
frames are composed afresh from all the windows (the vendor's
BUF_REPEAT). 37-72 % of the scaler's jobs repeat a picture unchanged
(55 % for 64 D1 tiles at 15 fps, 72 % for one 4K camera full screen):
this, not the engine, caps the NT98332 near 800 pictures a second. Not
skippable from vigild: a skip needs the display frame to keep the
window's last picture, which the scheduler's frame rotation does not.
The open `gs`'s keep-frame does it: each display frame starts as a copy
of the last one (HWCOPY on NA51103; the GM2D on NA51068, off there by
default until measured on a board) and only the windows with a new
picture are scaled. While `/proc/videograph/gs/sch` reads "keep-frame
on", the Mode counts each tile at its camera's rate (`tile_hz` 0,
`nvt_gs.h`) instead of the tick.

The Mode counts them (`nvt_det_budget`'s neighbour in `mem_init`,
`hal_mem_budget_t`): the engine at H.264's figures, 90 % the most; the
sessions read from `max_total_cam_ch` (the grid's and the channels
analysed); on NA51103 the pictures and scaler jobs a second (each tile
30 a second) against about 1900; on NA51068 the scaler's input against
450 Mpx/s, and every rate warned of from 70 % (the memory bus), 80 %
elsewhere. Every camera is counted at 25 fps. A row past one does not fit
and says which; the channels analysed are cut to what the sessions and the
engine leave beside the live view. A hybrid row of an NT98321 (analog
inputs and IP cameras) is refused past the 20 sessions or the scaler,
each analog live view counted at 15 pictures a second (8 1080p-class
inputs about 250 Mpx/s, an estimate); analog-only rows keep every class.
Without detection here (no engine or no model), the HDAL memory it would
have had goes to the decoders' pools, in their proportions.

## Video memory

The decoders, the planes and the recorder's analytics share the HDAL
memory the device tree gives (`hdal-memory`: 674 MiB on an NBD80N36RA's
NT98332, 382 MiB on an AHB8008R-LME-NVT's NT98321), laid out into pools
by the first HDAL process of a boot (`pools_init`; libhdal does not lay
them out again: a vigild started later gets the first one's). Without a
picture size chosen in the Mode, the decoders' and planes' pools are the
open libhdal sample's proportions times the integer multiple that fits,
and the user pool gets detection's ask: on the NT98332 153 MiB of decoded
pictures for at most 29 MiB used, 178 MiB for detection, 195 MiB never
laid out. An NVR's Mode with a picture size (`mode.max_res`,
[detection.md](../detection.md#what-fits-the-modes-trade)) lays them out
for what it runs instead (`nvr_layout`) and gives the user pool the rest.

**A decoder's pools, measured** with `tools/nvt_decmem` (one decoder of
each size opened as `dec_make` opens a channel's, videodec, videoproc and
a hidden videoout window, vigild stopped; the layouts read from
`/proc/videograph/ms`), on an NT98332, H.264 and H.265 alike, one or two
references alike; P is the picture's 64-aligned pixels:

| pool | a decoder's | 704x576 | 1920x1080 | 3840x2160 | 4000x3000 |
|---|---|---|---|---|---|
| `disp_dec_out` | 3 pictures of 25/16 P (4:2:0 and a sixteenth of motion information) | 3 x 633600 | 3 x 3264000 | 3 x 13056000 | 3 x 18950400 |
| `disp_dec_out_ratio` (NA51103) | 3 reduced copies of 3/8 P | 3 x 152064 | 3 x 783360 | 3 x 3133440 | 3 x 4548096 |
| `disp_dec_in` | a bitstream slot of 9/10 P + 0.4 MiB | 784382 | 2299494 | 7939686 | 11334860 |
| all | | 3.0 MiB | 13.8 MiB | 53.9 MiB | 78.0 MiB |

Decoders add up (four D1, a 1080p and a 4K one open together: the sum of
each's). An NT98321's running layout has the same picture and slot sizes
(633600 and 784382 at 704x576) and no reduced copies: 2.6 MiB at D1, 11.5
at 1080p, 44.9 at 4K. The video plane's pool is 13 frames of 1080p 4:2:0
(40 MiB), the UI plane's 8 MiB (32 bits a pixel), the zero channel's
encoder's references 12.5 MiB at 720p.

Three references and three pictures are refused by libhdal ("pool 0
counts 30 too small for 3 references", start -10): a decoder now gets one
picture more than its references where a stream has more than two.

**The layouts on the NT98332**, 36 channels at 8MP (the first vigild of a
boot each, the HDAL log's figures):

| local display | decoders, planes, base | analytics (user pool) |
|---|---|---|
| live view | 353 MiB | 321 MiB |
| live view at 4MP | 292 MiB | 382 MiB |
| menus only | 70 MiB | 604 MiB |
| none | 46 MiB | 628 MiB |

The cameras showed and recorded in the live view, detection ran in all
four; with no display there is no plane and no UI, HDAL serves the
analytics' decoders only. A 4K and two 5MP-class cameras (2592x1944,
2880x1620) were shown from their sub-streams at 4MP.

## Recorder detection

On NA51103 (NT98331, NT98332) and NA51068 (NT98321, NT98323) the recorder
looks at the cameras itself ([detection.md](../detection.md)):
`nvt_detect.c`.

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

**The motion measure:** for the gate before a look
([detection.md](../detection.md#the-motion-gate)), the scaled picture's luma
goes to the DEI engine through opennovatek's `open_dei_motion.ko`
(`/dev/dei_motion`; on NA51103 over `open_kdrv_dei.ko`, on NA51068 over
`open_dei321_drv.ko`, the same device and calls): handed over as a packed
4:2:2 picture of half the width (the engine takes nothing else; luma is
all motion needs), its temporal noise reduction compares it with the
camera's last picture as the engine denoised it and says which blocks of
32 lines by 200 or 256 pixels moved (36 at 640x384). That reference (240
KiB a camera) and the picture the engine writes beside it (one for all)
come from the user pool, within detection's room: an NT98321's kernel,
after a day, had no 256 KiB in one piece for the module to take. One
moved block is motion, but for a block that moves in more than 15 % of a
camera's pictures over about a minute (a clock in the picture, a blinking
light), which no longer counts (`src/platform/motion/mblock.h`). When the
DEI fails a camera (no room, a failed run), the CPU measures it for a
minute, then the DEI is tried again; without the module, its device is
looked for again every minute. A camera past the module's 64 slots is
always the CPU's. Measured on an NT98332
(NBD80N36RA-KL-V3), with the forced cycles then of 5 pictures every 1.5 s:

- 0.65-0.75 ms of the engine a picture, 0.8 ms from vigil's call to its
  answer;
- on snapshots of its cameras, still scenes, sensor noise and exposure
  drift gave no block, a person-sized object one to three;
- three cameras at `normal` (four looks a second each): the engine's load
  went from 22 % to 9-11 %, about half the pictures skipped; the forced
  cycles are most of what is left;
- without the module the CPU measures the luma through the uncached
  mapping, every 4th pixel each way: 4.3 ms a picture (every pixel, 39-44
  ms, more than the look it would save), the same 10 % load. It stops
  where a picture costs over a third of a look.

On an NT98321 DVR (two network cameras at `normal`, the DEI otherwise
idle: no analog input in use):

- 0.87-0.91 ms a picture from the module's queueing of the job to its
  end, on average (the worst in a minute 1.6-6 ms);
- a still camera: no block in 234-241 of 240 pictures a minute; the other
  had one block, always the same, moving in about a quarter of its
  pictures, 50-81 more looks a minute until it was learned as habitual;
- the engine (the CNN) busy 15.7 % with no gate (8 looks a second), 6.5 %
  with the DEI's map as it is, 4.7 % with the habitual block left out,
  3.5 % with forced cycles of 2 pictures every 3 s instead of 5 (1.8 looks
  a second); vigild's CPU 55 % of a core before, 49 % after.

`GET /api/v1/ai/recorder`'s `gate` says which measure ran and what a
picture cost.

**The memory:** the arena (7.8 MB), the scaled picture and per channel a
bitstream block and up to three pictures (the latest, one a look holds,
one being decoded) come from the user pool. `pools_init` makes that pool
96 MiB larger when the board has the engine and the model, out of the HDAL
memory left over once the decoders' multiplier is set, never at their
expense. Where less is left (an NT98321 beside its analog inputs' pools),
it takes what is left after the TV output's share, from 24 MiB (the shared
part and one 1080p channel; less: no detection), and logs how much. A
channel is opened for detection only while its worst case fits in what was
set aside, so detection never takes the previews' or JPEG's blocks; one
that does not fit is logged and tried again later.

What was set aside is read back from the pool HDAL made, not taken from
the ask: the pools stay laid out after the process that laid them ends,
and the next one's layout is not applied (the open libhdal's
`hd_chip_mem_init`), so a vigild started after another since boot has
that one's user pool. On an NT98332 whose pool was 128 MiB, the first
vigild's, a later one asked for 178 MiB and counted on 146 MiB of it for
detection: with two 4K cameras read for plates, `hd_mem_alloc_blk: no
14413824 bytes in pool user_blk_ddr0` 14 to 23 times a minute. Now it logs
`the user pool is 131072 KiB, laid out before this vigild (178552 KiB
asked): detection has 93832 KiB`, and counts on that.

**Reading the outputs:** through the arena's cached mapping, the outputs'
lines invalidated after each run (`hd_common_mem_cache_sync`, from the
device); the uncached mapping only where that is refused. Read uncached, an
int16 costs 0.35 us on NA51068's Cortex-A9: 13 ms a look for the class
maps alone, against 1.1 ms for the whole decode from the cache.

**Measured on an NT98332** (AArch64, open modules, real cameras: three of
the board's eight streaming, at Normal):
- the CNN 15.4 ms a look (908 looks), NUE2 0.53 ms (911);
- 13 looks a second for the 12 asked;
- people found on two cameras, reported as their `human` events (origin
  `recorder`) and to `rec_human`'s rule.

**NA51068:**
- open_kdrv_ai is the NA51103 driver with NA51068's register table
  (opennovatek `drivers/na51068/kdrv_ai`); OpenIPC's nt98321 image loads it
  and ships `yolov8n.nvtm`.
- NUE2 is the NT98520 generation; the list above works unchanged: its
  YUV-to-RGB matrix, chroma handling and rounding are NA51103's byte for
  byte, measured with opennovatek's `tools/nue2_run` against a host
  reference (its 0x05C is the mean's input size, unread without the mean;
  it only scales down, and between rows first).
- The decoder writes H.265's MB info after each picture: open libhdal
  counts it in a `265D` frame's size there (before, every H.265
  detection decode was refused, "too small for DST_BG_DIM ... and its MB
  info").
- `max_total_cam_ch` is 20 (OpenIPC's nt98321 image): the display's and
  the detection decoders together.
- The display has to be high on the DDR arbiter (OpenIPC's nt98321
  `load_novatek` sets LCD310's master high, statically and dynamically,
  and the CPU high). Left low, the looks' decoding, scaling and CNN took
  its reads at 1920x1080@60 and LCD310 ran out of picture: the monitor's
  picture tore, more with each camera looked at.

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

### Face search

With `sface-112.nvtm` (OpenIPC/nvtnpu-models' SFace,
[detection.md](../detection.md#face-search)) where vigild looks for models
and Face on, each face the recorder keeps is given a likeness
(`hal_det_face_embed`, `nvt_face_embed`): its five landmarks, kept from
the look in its head crop's pixels, fitted to the 112 x 112 template
(`face_align_fit`); every template pixel taken back through the inverse
similarity into the 160 x 160 crop (the scaler's cut of the decoded
picture, Cr-first 4:2:0, video range), sampled bilinearly, turned into
R, G, B (BT.601) less 128 in the network's input; the CNN runs it, the
128 int16 outputs times the output tensor's scale. The network is its own
HDAL allocation (23,248,896 bytes), loaded at the first face that asks,
only where it fits detection's room beside the channels; it is counted in
the room from then on. `VIGIL_EMBED_PROBE=<dir>` runs every `.rgb` there
(112 x 112 planar R, G, B, an aligned face) through it once it is loaded
and writes `<name>.emb` (128 int16) beside each.

**Measured on an NT98332** (the probe, six faces of nvtnpu-models'
evaluation set aligned by its `sface_crops.py`): cosine 0.989 to 0.997
against the FP32 ONNX's embeddings, mean 0.993 (the compiler's simulator
says 0.995 on its 25 faces); 17.2 to 17.8 ms a face (the CNN run, its
cache work and the copy in); the arena 23,245,936 bytes. Faces kept on a
board without a recording disk are not stored, so the likeness of a
camera's face was not run end to end there.

### Plates

Where vigild finds a whole plate set (`models_path`: `models.path`, the
disk's `vigil-models`, then `/usr/share/vigil/models`; the set chosen in
Plate models, `models.plates`, else the first whole one), Recorder events
offers Plate read ([detection.md](../detection.md#licence-plates)):
`nvt_lpr.c` runs OpenIPC/nvtnpu-models' plate networks on the same CNN
through `nvt_net.c`, the reader is `src/platform/lpr/`. The set is read from
the directory its manifest was found in, never mixed across them.

**What a board needs**, beside the detector's:
- a plate set from nvtnpu-models' releases (v3's `lpr-world-v2`, or v2's
  fixed-names Russian set, `lpr`), downloaded on Plate models or copied in
  by hand. They are built for the NT9856x (NA51089), whose CNN and `.nvtm`
  format these are, as `yolov8n.nvtm` is. A set is 4 to 7 MB compressed,
  more than the nt98332 image's 16 MB NOR has left beside the detector;
- 40 MiB more of the user pool: detection asks for it whenever it can run
  (the disks are not mounted yet when `pools_init` does). Plates are offered
  where the room set aside holds the detector's least (24 MiB) and all of
  it: 16 MiB of it is the networks' (12.8 MB) and the vehicle's picture,
  the rest the keyframes' decoder at up to 4096x2176 (a picture of 14.7
  MiB, 13.7 MiB at 3840x2176, and a bitstream block of up to 8 MiB),
  whatever the number of cameras. While a camera is read for plates and
  that decoder is not open, the detection channels leave its 24 MiB (they
  open first, the cars come later).

**A camera read for plates** is looked at on its sub-stream like any other
(its detection decoder at the sub-stream's size); each look tracks the
vehicles it found in the main stream's pixels (`hal_det_plate_frame`) and
says when one is due a read. With the main stream's next keyframe
(`hal_det_plate`):
1. the keyframes' decoder decodes it alone: one decoder path past the
   detection channels', shared by the cameras, opened at the stream's
   codec and size (`max_ref_num` the stream's, one picture in flight) with
   its picture block and a bitstream block sized for the keyframe (a
   quarter more, by the MiB, grown for a larger one up to 8 MiB) kept with
   it and counted against the room while it is open; given back 3 s after
   the last keyframe (`hal_det_plate_close`), opened again for another
   camera's size or codec, or a stream with more reference pictures (two
   plate cameras of different sizes open it by turns: kept at the larger
   size, a 3840x2160 keyframe decoded into its 4096x2176 block, and the
   videoproc refused to crop from it);
2. the reader picks the vehicles to read, the last look's boxes moved on
   to the keyframe's time; a second videoproc device (121) crops each from
   the full-resolution picture, with room around it, to 832x512 (the 4K
   picture is never scaled whole), read through an uncached mapping and
   made packed NV12 (HDAL's YUV420 is Cr first here, `LOOK_CR_FIRST`);
3. the spotter, then the STN and the recognizer for up to three plates, each
   one run of its `.nvtm` on the CNN (inputs int8, the picture less 128,
   planar; the STN's head and the decoder on the CPU); a half recognizer is
   run on the plate's top and bottom halves.

A camera without a sub-stream is looked at on its main stream (up to
4096x2176; an access unit up to 4 MiB, and the bitstream block grows,
within the room set aside, for a larger one, up to 8 MiB), and its looks
read the plates in their own pictures.

**On an NT98332** (aarch64), CAM5 a NETIP camera with a 3840x2160 H.265
main stream at 8 fps and an 800x448 sub-stream, the only one read for
plates, three more cameras looked at for people, vehicles and animals, 11
cameras shown at 1920x1080@60. Plates the old way (CAM5's main stream
decoded for every look) against from keyframes, no car in view, over 30 to
60 s:

| | main stream decoded | keyframes |
|---|---|---|
| the user pool in use (`/proc/videograph/user_buf_info`) | 58.8-59.4 MiB | 23.9-29.6 MiB; 44.3 MiB while a plate is read, for 3 s |
| the CPU, both cores (one core = 100 %) | 59.3 % | 51.0 % (no camera read for plates: 44.4 %) |
| vigild's own | 23.1-23.5 % (`recdet` 2.8 %, `det-decode` 1.9-2.0 %) | 21.6 % (`recdet` 2.8 %, `det-decode` 1.9 %) |
| a look (`look_us`) | 21.0-22.0 ms | 19.4 ms (no plates: 18.2 ms) |
| the engine planned, used | 112-113 %, 35-36 % | 34 %, 29 % |

Two cameras read for plates at once, CAM5 and CAM6 (both NETIP, 3840x2160
H.265 main streams, 800x448 sub-streams; CAM6 faces a yard of parked cars
whose plates it cannot see), CAM9 and CAM10 looked at for people,
vehicles and animals, 60 s after 60 s to settle:

| | main stream decoded (before) | keyframes |
|---|---|---|
| the user pool in use | 74.9-102.4 MiB | 30.2-44.9 MiB |
| `hd_mem_alloc_blk` failures | 22 in the first minute (its 14413824-byte pictures) | none |
| the CPU, both cores | 57.0 % | 43.4 % |
| vigild's own | 29.3 % (`recdet` 4.9 %, `det-decode` 2.8 %) | 24.2 % (`recdet` 6.3 %, `det-decode` 2.5 %) |
| a look (`look_us`) | 29.0 ms | 18.5 ms |
| the engine planned, used | 111 %, 43 % | 54 %, 35 % |

CAM6's parked cars had 68 keyframes read in 2 minutes (19 of them asked
for and answered in 12-489 ms; the rest the camera's own, the requests
being held to twelve a minute). With the plate
set but no camera read for plates, no keyframe decoder is opened and the
user pool is what it is without plates (12.3-13.5 MiB).

A known plate (М556ВХ 159 on a parked car), written by a local test hook
over CAM5's sub-stream pictures (800x448, in a block 832 wide) and over
the keyframes of its main stream, went the whole way: the sub-stream's
looks found the car, its keyframe was asked for and read, and the plate
was confirmed at 100 %. From the first picture with the car to the plate,
with CAM6 read for plates meanwhile:
- keyframes asked for once the car is due (its track confirmed on the
  second look): 592-737 ms (three runs);
- asked for at the first look that sees it, and the camera looked at
  again at its next picture: 409-685 ms (eight runs). The keyframe came
  214-362 ms after asking and was read as it came: 33-37 ms to decode
  it, 256-312 ms to read two vehicles (the car and another in the
  picture; 15-38 ms of it the hook's own writing).

A keyframe that says more reference pictures than the decoder was opened
for (made so by the hook) opens it again, and keyframes with fewer are
decoded on it as they are. Not yet shown: a plate from a real car passing
a live camera, cameras of other protocols.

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

NEON: OpenIPC's NA51068 toolchain is set up `-mfpu=vfpv3`, without NEON,
though every NT98321 and NT98323 is a Cortex-A9 with it (`/proc/cpuinfo`:
`neon vfpv3 vfpd32`). With a 32-bit hard-float toolchain that lacks NEON,
`cmake/platforms/novatek.cmake` adds `-mfpu=neon -mfloat-abi=hard` (the
same ABI, so the firmware's libraries link as they are) and says so
("novatek: NEON on"). An AArch64 build has it anyway.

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

### NA51068 (an AHB8008R-LME-NVT)

On an NT98321 AHB8008R-LME-NVT (two NVP6168C), Mode 8x1080N+16xIP, an
AHD 1080P camera on BNC 3 and the box's own TV out (CVBS PAL) looped
back to BNC 1:

- the plan 4-mux on both edges at 297 MB/s (74.25 MHz slots); the camera
  on CAM3 (BNC 3, chip 0's channel 0) as AHD 1080P25, 960x1080 at 25 fps;
- CAM1 (BNC 1) with `signal: cvbs` as CVBS PAL 960H four times over,
  its VI channel 960x576 interlaced at 25 fps with `horiz_dup` 2X_OVS,
  50 frames in 2 s on both paths and no error in the capture's
  diagnostics, at the same time as the camera on the same port; with no
  signal there the decoder's own no-video pattern came through whole at
  that size. Its picture was black then: the decoder locked (no video
  loss) but its classifier named nothing (0xFF), in the no-video mode
  too (since the TV out's trim fix it names it, below);
- the main encoders follow: H.264 960x576 at 25 fps for CAM1, 960x1080
  for CAM3; a format change restarts the input's encoder and live view
  at the new size.

Not seen yet: 720P, TVI or CVI cameras, a camera unplugged and replaced
while running.

The second chip's inputs (CAM5-8), later on the same board, nothing on
BNC 5-8: their live views did not start (`capture start: -10`) and,
started by hand, their channels counted no frame (the capture measured a
few lines of random length a frame, `MEASURE_RESULT`) for two causes:

- a channel the core hides (one without a picture yet) had no scaler
  output, and libhdal refused its line; now a hidden input's line has one
  and starts;
- chip 0's port 2, left on by the driver's init (`0xCA` 0xFF), drove
  XCAP 1 against chip 1's port B; with the unused ports off (0x22 on
  both chips) chip 1's four channels counted 25 frames a second each
  (VCAP diagnostics, `CH_EN` 0x5555 as the stock application's), the
  empty inputs showed "No video", and chip 1's colour pattern (bank 0
  `0x78`/`0x79` 0xAA with `0x7A`/`0x7B` 0x11, set by hand) came through
  whole in CAM5's and CAM7's snapshots.

CAM1 with `signal: auto` (the TV out's CVBS loopback on BNC 1, the TV
out trimmed): named CVBS PAL 960H by the classifier at bring-up after
two boots (the chips reset, every channel in the no-video mode) and
after vigild restarted, and shown; set to AHD and back to auto, told
CVBS PAL at once; with the TV out switched to NTSC
(`display.tv_standard`) it followed to CVBS NTSC 960H, 960x480 at 30,
and back to PAL. The 0xFF above was the untrimmed TV out's signal: the
vigild before this change names it too now.

Then Mode 8x1080P+16xIP (applied through `PUT /api/v1/system/mode`, a
reboot): the Mode listed 8x5M-N, 8x1080P (both "at 12 fps"), 8x4M-N (15)
and 8x3M-N (18) above 8x1080N; the plan AHD 1080P12.5, 4-mux on both
edges at 297 MB/s; CAM3's camera kept sending 1080P25 after the RT/NRT
command (the classifier stayed at 0x31, the command sent again by hand
with vigild stopped changed nothing), so it ran halved in its slot,
960x1080, beside CAM1's CVBS, both inputs' live view and encoder paths
running (the capture's P0 and P1 counts alike, no error) and the
snapshots showing both pictures. A whole 1080P12.5 picture, and the 5M-N,
4M-N and 3M-N rows, have not run: no camera here sends those. Before the
pools were cut down, the 1080P row needed 460 MB of the 382 MB of HDAL
memory and vigild could not start; with the live view at full width the
display's pool ran short and the live view stalled.

Then the network cameras on that board (NETIP, H.265: CAM9-11 1920x1080,
CAM12 2688x1520, CAM13 2592x1944, CAM14 3840x2160, sub-streams 800x448
and 640x360), each maximized through `PUT /api/v1/config/live` and its
snapshot read from the display:

- the firmware loads `open_h26xdec` with `h26xd_max_width=2560
  h26xd_max_height=1440`; before, CAM12-14 maximized were black (the
  driver logged `2688x1520 does not fit (buffer 2688x1536)`, `2592x1944
  does not fit`, `3840x2160 does not fit` once a second, vigild "decoder
  H.265 2688x1520" without an error), CAM9 at 1080p showed. After, vigild
  logs "the decoder takes up to 2560x1440" and that the three main
  streams are over it; maximized, CAM12-14 show their sub-streams
  enlarged (the snapshots' pictures, no "does not fit" in the kernel's
  log), CAM9 its main stream;
- the windows moved together: the number of `vpd: apply Video_1` and
  their span per layout change in the kernel's log, and vigild's own
  timing of the painting (13 display frames at 1080p, 1 GB/s), as above.
  The monitor itself was not looked at.

Then the recorder's detection on that board (Mode 8x1080N+16xIP, the
firmware's open_kdrv_ai and `yolov8n.nvtm`), CAM3 (AHD, H.264 960x1080)
and CAM9-14 (H.265 sub-streams 800x448 and 640x360) at Normal for Person,
Vehicle and Animal:

- `pools_init` set aside 49500 of the 100352 KiB asked for (the board's
  382 MB of HDAL memory beside the analog inputs' pools); all seven
  channels fit in it;
- 4 looks a second on each of the seven, 28 a second, the engine 89-94 %
  used, none behind; a look 32-34 ms (CNN 22 ms, scaler 6, NUE2 1.2, YOLO
  decode 2.7: the CNN alone runs 15.9 ms on an idle board);
- people and cars on CAM3, CAM9, CAM10, CAM13 and CAM14 reported as their
  `human` and `vehicle` events, origin `recorder` ("car 57%", "person
  58%");
- with Face on too (`yunet-160x160.nvtm` through `models.path`), the face
  stage 10.8-11.6 ms a look that had people, face events (origin
  `recorder`, "face 69%") on CAM9 and CAM10 and `rec_face`'s rule; whether
  those were real faces was not checked against the pictures. Face crops
  under 64 pixels are now the scaler's least window (before, the kernel
  enlarged them itself about once a second, "src_crop resized to the
  minimum 64");
- before the libhdal fix above, the six H.265 cameras had no picture (the
  decoder refused each job); before reading the outputs cached, a look
  took 40.6 ms and the cameras got 2.2 to 3.6 of their 4 looks a second.

Then the display beside detection on that board (Mode 32xIP, nine network
cameras, eight NETIP and a Dahua, sub-streams shown in 3x3, `display.output`
1920x1080@60): LCD310's underrun status (`INT_STS` bit 4), cleared and
looked at every 10 ms for 30 s, with the arbiter as it was (every master
low but the CPU): up in 10 of 3000 looks with no camera detecting, 259 with
two, 756 with four, 923 with six, 1332 with nine (the arbiter's utilization
91 % on average); the owner saw the picture tear. The display's dynamic priority alone (the SDK's vg_boot.sh):
844 with six. Set high as well: 11 of 3000 with six, 23 of 12000 with nine,
11 of 6000 with none; the decoders and the CNN kept their rates (33 looks
a second, no decode failure). Booted from an image whose `load_novatek`
sets it: 10 of 6000 with nine; the display's scaler then dropped a tick of
its 30 a second now and then (9 in 30 s, its ten windows' counts summed),
none before. At 1280x720@60 there were none in 30 s with nine detecting,
before the change. Whether the owner still sees the tearing has not been
asked yet.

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

The analog inputs, in the same machine with `board=ahb80n04r-mh` (its
NVP6158C model on I2C 1, wired as the board's application wires it),
`open_fvideo`, `open_vcap316_common` and `open_vcap316_host0` loaded by
hand before vigild (the image's `load_novatek` does not load them yet),
the Mode applied through `PUT /api/v1/system/mode`:

- found: "analog decoder NVP6158C at 0x60 (rev 1): 4 inputs, 2 ports",
  "board AHB80N04R-MH: 4 analog inputs"; the Mode offers D1, 960H, 720N,
  720P, 1080N and 1080P rows of all four inputs, alone or with IP cameras;
- `4x720p+16xip`, one camera (`ahd-cameras=0x1`): "inputs 1-4 AHD 720P25
  ..., 2-mux on 2 ports at 148500 kHz", "capture: VI 0,1 ..., 2-mux,
  1280x720@25"; the model's capture picture in CAM1's tile, "No video"
  in the other three (the chip's video loss: "CAM2 input 1: no signal",
  `video_loss` alarms), `/proc/vcap316/vcap0/vcap0.0/status` channels 0,
  2, 4, 6 active at 1280x720 P 25 with paths 0 (live view) and 1 (encoder)
  started;
- `4x1080p+16xip`, four cameras (`ahd-cameras=0xf`): "2-mux on 2 ports at
  297000 kHz on both clock edges" (2CH_DUALEDGE), every tile its own input
  (the model's chroma a step higher per input, in the inputs' order), the
  status `live` with the chip's "AHD 1080P25"; the 1x1 view of one input
  and back to 2x2; `snapshot.jpg?source=nvr`: the tile's 640x360 window;
- `4x1080n+16xip`: 960x1080 per input (2CH_MUX), each filling its tile;
- vigild restarted (`S95vigil restart`) with the capture up: the VIs the
  last run left taken down and registered again; without the capture
  modules: "hd_videocap_init: -10 (open_vcap316_common and _host0
  loaded?)", tried again every 30 s, the channels "no capture input".

The encoders run (both paths started, access units polled and handed
over: SPS and PPS ahead of the IDR, the channels' status live), but
the qemu-bench built here has no x264, so every picture it codes is a
filler NAL unit ("nvt-h26x: built without x264; filler slices
instead"): the streams' pictures, recording and RTSP of an analog input
were not checked. Not run: playback borrowing an analog input's channel,
an IP camera beside the inputs, CVBS, the AHB80N16T-LM-V2's row.
