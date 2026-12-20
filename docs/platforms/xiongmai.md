# Xiongmai

| | XM8536D | XM8536E |
|---|---|---|
| Boards | NBD88X09S-KL (256 MB RAM, 8 MB flash) | NBD88X16S-KL-V3 (256 MB RAM) |
| Role | NVR: records network cameras; the screen on HDMI and VGA, with sound. **Decoder off by default: the tiles show no picture** | NVR, the same, with H.265 cameras live in the tiles |
| `VIGIL_PLATFORM` | `xiongmai` | `xiongmai` |
| Drivers | [openxiongmai](https://github.com/OpenIPC/openxiongmai)'s open modules, called directly: `open_vo`, `open_mmz`, `open_i2s`, `open_acodec`, `open_h265d` | the same (the XM8536E's builds) |
| UI format | ARGB8888, per-pixel alpha | ARGB1555, one bit of alpha |

## Screen

HDMI and VGA carry the same picture at the same time (one VO device), at
1920x1080 (60 or 30 Hz), 1440x900, 1280x1024 or 1280x720 (60 Hz). On HDMI,
1440x900 and 1280x1024 need an `open_vo` that sets it up for the VESA modes.
"auto" is the monitor's own mode, from the EDID `open_vo` reads on a hot-plug
(it needs `hdmi=1`, the XM8536D's default): its native timing when that is
one of these, else the largest of them the EDID lists (a 4K television gets
1920x1080). Without a monitor's EDID (VGA alone), "auto" is 1280x720.

Each tile is a channel of its own on the VO's video layer, the UI above them
on the image layer. Both layers are vigil's 1280x720 screen, which the VO
scales to the output. Until there is a decoder the channels stay hidden and
the tiles are black. What `open_vo` allows, for the decoder to come:

- A channel has no scaler: pictures must arrive at their tile's size, and
  there is no digital zoom.
- A channel that has buffers moves only while no other has any. So a new
  layout sets the whole video layer up again.

The UI has two cached MMZ blocks, flushed before they are shown. The mouse
pointer is on the VO's cursor plane (up to 32x32 ARGB1555, in the output's
pixels), scaled with the output mode, so it moves without the UI being
redrawn. The plane reads the bitmap's rows as long as its window is wide,
and shows nothing until its opacity (the effect word's +0x902c byte) is
set; near the right and bottom edges the window is cut down and the bitmap
packed again, so the arrow's tip reaches the last pixel.

Display → Picture sets `open_vo`'s colour controls (luma, contrast, hue,
saturation) on HDMI and VGA alike; sharpness is not there. Until a setting
other than standard, the controls are left as the driver set them.

The XM8536E's image layer (the UI's) reads at most 4096 bytes of a line: a
longer one wraps, its tail shown at the left (on an NBD88X16S-KL-V3 the
clock came out twice, and no register lifts the limit). A 1280-pixel
ARGB8888 line is 5120 bytes, so there the UI is ARGB1555 at the same
1280x720, a pixel opaque from half its alpha up (the layer's alpha1 set,
without which every pixel is transparent). vigil picks it when
`/proc/umap/vo` names `xm8536e_vo`, and when `open_vo` refuses an ARGB8888
layer that long.

## What this HAL does not do yet

The decoder puts pictures only into the tiles: `hal_dec_still`
(snapshots at the main stream's size, the Day summary's recording
pictures) answers that it is not on this platform yet, and the Console's
pictures are the menus over black (`hal_caps()->video_grab` 0: the
Console's bar says so, as there is no video to read back). The snapshots
are the cameras' own. Streams with B-frames are not decoded yet (the core
takes the camera's other stream, or none).

## The Mode's table

The shared NVR table ([detection.md](../detection.md#what-fits-the-modes-trade)).
With no decoder (`max_decoders` -1: `VIGIL_XM_DECODER=off`) no row decodes
a camera; with one, as many as there are tiles, the decoder's memory not
counted (not measured yet). There is no analytics engine. The memory
counted is the UI's two frames in the MMZ, which is **estimated**:
`open_mmz` reports no total.

## Sound

One camera's sound plays on both outputs: HDMI (`/dev/hdmi`, 32 kHz stereo) and
the line out (`/dev/ao`, 8 kHz mono). vigil's 48 kHz comes down to each, and
the volume is applied to the samples. HDMI needs an `open_vo` that sends the
audio InfoFrame. If `/dev/hdmi` fails, the line out plays on and HDMI is tried
again every 5 seconds.

The codec's input (`/dev/ai`, 8 kHz mono), where the board has `open_i2s`'s
`ai`, is the microphone for talking to a camera from the recorder.

Known issues, on an NBD88X09S-KL:

- `open_vo` saw the HDMI plug but read an EDID of all zeros with every
  monitor tried, so "auto" falls back to 1280x720.
- After an overload on the audio input (a cable plugged in while it is on),
  `/dev/ai` gave only silence until `open_acodec` was loaded again.

## Decoder

The decoder is the SoC's VeriSilicon VC8000D (`open_h265d`, `/dev/h265d`),
driven by vigil's own code: `vc8kd.c` runs one picture at a time from a
register image, and `vdec_xm.c` feeds every channel from one worker thread.
The core's post-processor writes each picture at its tile's size straight
into a buffer of the tile's VO channel (`open_vo` hands them out and shows
what it is given back), so no picture passes through the CPU.

`VIGIL_XM_DECODER` in vigild's environment picks what runs while the
decoder is brought up; without it both the XM8536E and the XM8536D decode
H.265 (`h265`; the XM8536D's known faults are tracked in OpenIPC/vigil#100);
`off` turns it off:

- `h265`: H.265 and H.264 decoded for real. The stream side (`src/core/h265_hdr.c`)
  parses the parameter sets and each picture's first slice header up to its
  reference picture set, derives the picture order count and the reference
  pictures, and keeps the decoded picture buffer's slots; `vc8kd_h265.c`
  writes every register the picture needs from that (the field positions in
  `vc8kd_regs.h`). Streams that reorder pictures (B-frames) are refused,
  as the post-processor puts pictures out in decoding order: the core then
  takes the camera's other stream. H.264 is the same with
  `src/core/h264_hdr.c` and `vc8kd_h264.c` (below).
- `plumbing`: both codecs with only the registers qemu-bench's model reads
  (the mode, the stream, the post-processor's output).

Both run in qemu-bench's `xm8520d` machine (two cameras at once, layout
changes while decoding), whose decoder model decodes with libavcodec and
does not check the registers it does not read. Not run on a board yet. The
`h265` register images were set against those of a decoder that works on an
NBD88X09S-KL (six pictures, IDR and P, at the coded size and scaled down):
vigil's are the same, register for register. Not covered by those records
yet: long-term reference pictures, scaling lists, tiles, cropping, PCM.

What an NBD88X09S-KL showed (core 0x80017030, build 0x1f52): IRQ 108 is the
decoder's; H.264 decodes only in mode 15 (High 10), a mode 0 run hanging the
core until a reboot.

What an NBD88X16S-KL-V3 (XM8536E, core 0x90011010, build 0x1fa7) showed,
with two NETIP cameras (H.265 2688x1520 / 800x448 and 1920x1080 / 704x576):
the sub-streams decoded into a 2x2 layout's 640x360 tiles and the
2688x1520 main stream into a 1x1 layout's 1280x720, whole and in colour,
with no decoder timeouts, `vigild` at about 5% of the CPU. Its
`open_h265d` is VeriSilicon's later driver (the XM8521DV200's), whose ioctls
`vc8kd.c` tells apart from the XM8536D's: reserve and release take their
word through a pointer, the registers go and come back as the core's whole
0xc00-byte window, and its wait has no time limit, so vigil breaks a run
off after 2 s. Its post-processor is not at swreg320 but at swreg384, with
a mask of the units in use in swreg353 (`vc8kd_pp384`); the positions are
the field table in the board's stock application, and that application's
set-up. Its crop and visible size count pixel pairs (a whole size read
past the picture, into the next one), and it scales down from
in * 65536 / out: the other form its application has, out * 65536 / in,
hung the horizontal pass.

H.264 runs in mode 15, the core's High 10 pipeline, which takes 8-bit
streams too. The core parses each slice header itself: it is told how long
the picture order count fields and `dec_ref_pic_marking()` are, and does
the reference list modifications from the references' frame numbers. The
stream side (`src/core/h264_hdr.c`) works out the rest (POC, reference
marking with the sliding window and memory management operations, the
initial lists); frames only (no fields, MBAFF or slice groups). Its table
buffer holds the CABAC initialisation values (`vc8kd_h264_cabac.h`,
generated by `scripts/xiongmai/gen_h264_cabac.py` from the standard's
tables as FFmpeg lists them), the references' POCs and the scaling lists;
the core reads it with its words swapped in pairs (`DEC_TAB_SWAP` 3, as
the stock application sets it), without which every CABAC picture was a
stream error. On the XM8536E the reference registers are entries of the
reference list (the P list's order), not DPB slots as VeriSilicon's code
for its own cores has them: with slots the P pictures were predicted from
the wrong pictures, old ones showing through. The first slice is where the
core's stream starts: given the SPS and PPS in front, it parses them as a
slice.

H.264 was run on the NBD88X16S-KL-V3 from a test camera on the board
itself (a small NETIP server serving x264 files, 704x576 at 15 fps): Main
with CABAC and three references, and Baseline with CAVLC, into 640x360
tiles beside the two H.265 cameras, no decoder errors. The tiles, read back
from the VO buffers, match ffmpeg's decoding of the same pictures as
closely as the H.265 path's do (PSNR about 26 dB, both; the difference is
the scalers'). The lab's cameras could not be switched to H.264: their
configuration took it and read back so, but they kept sending H.265. H.264
has not run on the XM8536D yet.

What `open_vo`'s buffers mean for the decoder:

- A buffer it gives out must be given back, filled or not: it shows it, and
  a layer is set up again only when none is out.
- A channel must be enabled and shown to give buffers, and hidden and
  disabled before the layer is set up again.
- The buffers have no width of their own: the channel's window is it.

## Build

With OpenIPC's toolchain for `xm8536d_lite` or `xm8536e_lite`:

```sh
cmake -B build -DVIGIL_PLATFORM=xiongmai -DCMAKE_TOOLCHAIN_FILE=<buildroot output>/host/share/buildroot/toolchainfile.cmake
cmake --build build -j
```
