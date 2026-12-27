# Xiongmai

| | XM8536D | XM8536E |
|---|---|---|
| Boards | NBD88X09S-KL (256 MB RAM, 8 MB flash) | NBD88X16S-KL-V3 (256 MB RAM) |
| Role | NVR: records network cameras; the screen on HDMI and VGA, with sound. The decoder on by default, H.265 and H.264 in the tiles; its known faults on this chip are tracked in OpenIPC/vigil#100 | NVR, the same, with H.265 and H.264 cameras live in the tiles |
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
on the image layer. On the XM8536D both layers are vigil's 1280x720 screen,
which the VO scales to the output. On the XM8536E both are the output's own
size: the decoder's post-processor scales each picture to its tile at the
output's pixels, up as well as down (`vo_out_native_video`), and the UI is
scaled by vigil (below). At 1080p the VO scaling a 1280x720 video layer
1.5 times took the decoder's 640x360 tiles (themselves scaled down from
the cameras' 800x448 and 704x576 sub-streams) up to 960x540 again, soft
and with the compression's blocks enlarged; the 960x536 tiles made
straight from the streams are sharper and match ffmpeg's scaling of the
same pictures more closely (PSNR 28 dB against 26). `open_vo` makes the
layer's block at the first layer set after a reset, for that size, and
never makes it larger, so vigil's first set on the XM8536E is 1920x1080's
(9.5 MB of media memory, 4.2 MB at 1280x720); a larger layer it refuses
is left at the screen's size, scaled. Until there is a decoder the
channels stay hidden and the tiles are black. What `open_vo` allows, for
the decoder:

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
ARGB8888 line is 5120 bytes, so there the UI is ARGB1555, a pixel opaque
from half its alpha up (the layer's alpha1 set, without which every pixel
is transparent). vigil picks it when `/proc/umap/vo` names `xm8536e_vo`,
and when `open_vo` refuses an ARGB8888 layer that long. The layer's
format register (+0x6038) takes no other: values 0, 2, 4 and 6 read
ARGB1555, 3 and 5 ARGB8888.

The ARGB1555 buffers are the output's size (1920x1080 is 3840 bytes a
line), and vigil scales its 1280x720 UI into them with the shared scale
the Novatek HAL uses (`src/platform/pic/px_scale.c`): bilinear on the
8-bit alpha before it is cut to one bit, the colour dithered to 5 bits a
channel with a 4x4 ordered pattern. Left to the VO, a 1-bit picture is
scaled by repeating pixels: at 1080p every other column and row twice, so
text had strokes of uneven width, letters lost strokes (the tiles' names
and the clock, 9 to 12 pixels high at the default UI size, were the
worst), and the menus' dark gradient showed eight bands. The two buffers
take 8 MB of media memory (3.6 MB at 1280x720). A full screen takes about
65 ms of the two Cortex-A5 cores (the rows split between the UI thread
and a helper); a refresh copies the last one's changes from the buffer on
the screen rather than scaling them again. At 1280x720 the buffers are the
UI's size and only dithered.

## The video read back

The Console's pictures have the cameras in them, and `hal_display_still`
gives a tile's picture. Both read each channel's newest buffer, the one
last given to `open_vo`, mapped from `/dev/mmz` (uncached) at the size of
the channel's window, without holding the decoder up. `open_vo` gives that
buffer out again only after another picture has replaced it on the screen,
so a copy that takes longer than two pictures of its camera may be torn.
With `hal_caps()->video_grab` 1 the Heatmap's motion is measured on the
tiles too, a picture a second each.

On an NBD88X09S-KL (XM8536D, output 1920x1080, its video layer 1280x720,
three cameras in a 2x2 grid) reading 1280x720 of NV12 took about 10 ms, 23
at worst. A Console viewer got about 3 pictures a second at the screen's
size and 5 at half of it: composing and encoding them in software takes the
half core a viewer may have. Not tried on the XM8536E, whose layer is the
output's own size.

## The Mode's table

The shared NVR table ([detection.md](../detection.md#what-fits-the-modes-trade)),
**measured** on an NBD88X16S-KL-V3. The video memory is `open_mmz`'s
zone (110 MB there), and every layout has the decoders' shared stream
buffer (2 MB), the video layer's block (9.5 MB on the XM8536E, made for
1920x1080 whatever the output; 4.2 MB at 1280x720 on the XM8536D) and the
UI's two buffers (8 MB on the XM8536E), read from `/proc/umap/mmz` once
they are made. One decoder
is its DPB slots, each the picture with 64-aligned sides at 58/32 bytes a
pixel (H.264's NV12 and 80 bytes a macroblock of motion vectors; H.265's,
51/32 with its smallest CTBs, fits under it), four slots, and a 4 KiB
table buffer: on the board 800x448 with three slots took 1744 KiB and
704x576 with four 2532 KiB, as the rule gives. A stream that reorders
takes more (below). With no decoder (`VIGIL_XM_DECODER=off`) no row
decodes a camera. There is no analytics engine (no NPU, DSP or IVE on
the XM8536E).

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
  `vc8kd_regs.h`). Streams that reorder pictures (B-frames) are decoded in
  decoding order and shown in display order through `open_dma` (below);
  where the firmware has no `/dev/dma` (the XM8536D's loads no `open_dma`)
  they are refused, and the core takes the camera's other stream. H.264 is
  the same with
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
hung the horizontal pass. It scales up too (mode 1, (out - 1) * 65536 /
(in - 1) and its inverse, as the application sets it): at 1080p a 2x2
tile is 960x536, larger than the cameras' sub-streams. A test camera's
704x576 stream in such a tile, read back from the VO buffers, matched
ffmpeg's bilinear scaling of the same pictures at every place in the GOP
(PSNR about 28 dB; the difference is at edges, the filters').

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

Streams with B pictures are decoded in decoding order and shown in display
order: their pictures go to a buffer of their DPB slot's own, at the
tile's size, and on to the tile's VO buffer when they are due, copied by
`open_dma` (the PL330, one copy of luma and chroma together: the CPU
touches no pixel). The VO shows a channel's buffers in the order they are
given back and has no way to hold one. Such a stream's DPB is made again
with room for the pictures that wait, and decoding starts again at the
next keyframe; a tile whose size changes drops what waited. Run on the
NBD88X16S-KL-V3 with x264 and x265 streams with B pyramids from the test
camera: the three VO buffers held consecutive pictures in display order,
rising from one read to the next.

Playback of recordings goes through the same decoders (the live view
lends a tile's); on the NBD88X16S-KL-V3 a recording of the 2688x1520
main stream (on a loop-mounted vfat disk) played on the monitor.

A run of 36 minutes on the NBD88X16S-KL-V3 with four channels (the two
cameras' main streams and, as channels 3 and 4, their sub-streams),
switching between 2x2, 1x1 (each channel) and 3x3 every 3 minutes: no
decoder errors, 15 fps a tile (the cameras' rate; 11.5 on the 2688x1520
main stream full screen, its camera set to 12), `vigild`'s RSS between
13.0 and 14.7 MiB with no growth, the media memory back to the same
18.1 MiB each time 2x2 came back, `vigild` at about 6% of the two cores.

`hal_dec_still` (snapshots at the main stream's size, `source=nvr`, the
Day summary's and the plates' pictures) decodes a keyframe on a decoder
of its own, between two of the tiles' pictures, the post-processor writing
the whole picture unscaled into a buffer read back into the three planes;
its media memory is given back at once. On the NBD88X16S-KL-V3 the
cameras' 2688x1520 and 1920x1080 main streams came out whole, about 1.2 s
each with the JPEG encoding, the tiles decoding on.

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
