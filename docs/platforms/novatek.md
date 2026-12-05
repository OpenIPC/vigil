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
plane (plane 0, YUV 4:2:0), fitted at the camera's display aspect ratio
(`display.video_aspect: fill` is fitted too, for now); the display shows
that window. The UI is the GUI plane above it (plane 1, `/dev/fb1`,
ARGB8888): tiles are pixels of alpha 0. Where no picture is, the video
plane is painted black.

At start vigild does what a board's own application does first: it lays
the memory pools out in the HDAL memory the kernel was given (asked of
`/dev/nvtmem0`; the decoders' pools grow with that memory), then sets the
display up at 1920x1080, 1280x720 or 1024x768 (the UI's size). The display
is set up once a process: another output mode takes effect at the next
start.

Not yet: the zero channel and stills (the display's read-back), audio, the
output's margins and colour, digital zoom, analog inputs (VCAP on the
NA51068 DVRs), the hardware cursor (LVGL draws the pointer).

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

In qemu-bench's `nt98332` machine, AArch32, OpenIPC's 5.10 kernel with the
open modules and the open libhdal: two NETIP cameras (640x360 H.264) live
in the 2x2 view at 1280x720, each tile showing its own picture with the
UI over it, the empty tiles black; vigild stopped cleanly. Nothing has run
on a board.
