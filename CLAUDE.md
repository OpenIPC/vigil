# CLAUDE.md

Guidance for Claude Code (claude.ai/code) and other coding assistants working
in this repository. `AGENTS.md` is a symlink to this file.

Orientation only: what this is, how it builds, where things live, and the rules
that are specific to it. The design itself is in `docs/architecture.md`; read it
before changing anything structural.

## What this is

`vigil` is the DVR/NVR application for cheap recorder boards running OpenIPC:
one daemon, `vigild`, that takes cameras over RTSP, NETIP or Dahua's own
protocol (or local analog
inputs on DVR boards), shows them on HDMI with an LVGL UI for mouse and keyboard, and
records the compressed streams without re-encoding. One source tree builds for
HiSilicon (hi3536dv100, hi3520dv200, hi3521a, hi3521dv100), Rockchip (RK3588), x86 boxes
with Intel graphics (`intel`: VA-API through libavcodec) and a hardware-free
`generic` platform used by CI and as a plain Linux recorder.

On OpenIPC firmware it is meant to ship as the `vigil` package
(`general/package/vigil` in OpenIPC/firmware, being added for hi3536dv100):
started at boot by `/etc/init.d/S95vigil`, a copy of majestic's supervisor
(restart on crash with back-off, give up after a crash loop), and run with
`-s` so its log goes to syslog. `vigild` reads `/etc/vigil.yaml` (`-f`; YAML
like majestic's, or JSON when the name ends in `.json`), which its HTTP API
(`docs/api.md`) and on-screen settings rewrite with each setting's help as
comments; options override the file.

## The layering rule (the one that must not be broken)

- **`src/core` is pure C11 + POSIX.** No vendor header, no `#ifdef` on the
  platform, ever. It builds and runs its tests on an x86 host; CI proves it.
  If a feature seems to need platform knowledge in the core, the HAL is
  missing something: extend `src/hal/*.h` for every platform instead.
- **`src/ui` knows LVGL and `hal_ui.h` only.** The UI runs on the main thread;
  channel threads reach it only through `channels_status()` snapshots and the
  `events` ring. Everything else comes through `ui_model.h`, filled by
  `src/app/ui_bridge.c`; settings pages save through `config_put_json`,
  like the API.
- **`src/api` (CivetWeb threads) never drives channels or the UI.** (The
  zero channel's input goes through `kvm.h` into the evdev reader, as a
  USB mouse's would.) It reads
  snapshots (`channels_status`, `config_get`, its own `events` cursor) and
  writes the configuration store; the main thread applies a new generation.
  Camera passwords never leave the process: a camera's login is fields
  (`cam_addr.h`), never part of a URL, and its password is a sealed secret,
  `***` in API output and never logged. In vigil's files every
  password is sealed (`src/core/secret.h`, `docs/security.md`): a new
  secret setting is a `SCHEMA_SECRET` field, which `config.c` seals.
- **Pixels never pass through the core.** Decoded or captured pictures stay
  inside the platform (VDEC→VPSS→VO, MPP→RGA→DRM). The core handles
  compressed access units only.
- **Vendor SDKs, kernel modules and libraries stay outside the repository.**
  Their locations come from CMake variables or the environment, with no
  default that points into anyone's home directory. Do not write local paths,
  machine names or repository/remote topology into any tracked file.

## Layout

- `src/core/` — channel threads, the access-unit normalizer (`au_norm`), SPS
  parsing, the recording store (`rec_store`, `rec_pool`, `rec_read`, `mp4`:
  `docs/recording.md`), the video backup jobs that copy recordings to files
  (`bak_jobs.c`, reading the store through `bak_rec.c`), the uploads of
  snapshots and recordings to FTP shares, by channel and event (`nas_up.c` over the client in
  `ftp.c`), the segment writer (local inputs), events, small net/md5 helpers, the
  passwords' cipher (`secret.c`, AES-GCM through libmbedcrypto), random
  numbers (`vg_random.c`: strong for keys, nonces and session tokens,
  refused before the kernel's pool is ready; weak only where a value just
  has to differ), and the
  configuration: `schema.c` (generic engine), `config_schema.c` (every
  setting as a table row), `schema_yaml.c` (the file's YAML, via libyaml,
  to and from the same cJSON document), `config.c` (the file and the store).
- `src/core/ptz*.c` — moving the cameras (PTZ): a worker per channel,
  NETIP, Dahua and ONVIF backends, the moves' safety stops (`docs/api.md`, PTZ).
- `src/core/detect*.c` — what the cameras detect and how they are set
  (motion grid, sensitivities, lines, fields), read from and written to
  the camera over NETIP's `Detect.*` configuration (`netip_ctl.c`, a
  NETIP control connection) or ONVIF's Analytics service, a Dahua
  camera's motion over its own protocol, a Hikvision one's over ISAPI; written only
  when asked, read back after. `ai_events.c`: their events found again
  (the store's event log, the alarm log, the pictures) and counted, for
  the AI page and `/api/v1/ai/*`.
- `src/core/cam_io.c` — what a camera says it reports (NETIP's
  SystemFunction, ONVIF's event properties, Dahua's configuration tables,
  Hikvision's ISAPI capabilities), kept per channel for Events > Camera
  events, and its alarm outputs switched for the rules' `camera_out`, on a
  worker of its own.
- `src/core/det_box.c` — where in the picture the detections were: every
  source's box (XM's push, majestic's feed, ONVIF metadata, Dahua's IVS,
  Hikvision's rule regions, the recorder's own) as fractions, thinned into
  the store's boxes' log (`index/boxes.log`, Event search's area) and
  counted into `activity.c`'s per-hour grids (`vigil-activity`, the
  Heatmap; `docs/recording.md`, "Detection boxes and activity grids").
- `src/core/link_late.c` — a camera on a slow link, told from how late its
  pictures come (the tiles' icon, the status' `slow_link`), pure.
- `src/core/loiter.c` — loitering (Recorder events, Loitering): the
  recorder's looks' people and vehicles (else the camera's own boxes)
  tracked, a stay in an area past a time the camera's `loitering` event
  (`docs/detection.md`, "Loitering"). `day_sum.c`: a camera's day as
  tiles, repeats folded by kind, place and time (AI > Day summary); their
  pictures of recordings made and cached by `src/app/rec_thumb.c`.
  `lost.c`, `lost_job.c`: when a thing went, a box drawn on a recorded
  picture searched for in the camera's recording (`docs/recording.md`,
  "Lost things"); its keyframes decoded and read at the box in
  `src/app/lost_src.c` and `lost_pic.c`.
- `src/core/camset*.c` — a camera's own settings (image, encoding, OSD,
  light, exposure, privacy masks, regions of interest and the like), read and written in its protocol behind
  `cs_ops_t` (`camset_netip.c`:
  XM's configuration; `camset_dahua.c`: Dahua's configuration tables;
  `camset_hik.c`: Hikvision's ISAPI documents, changed in place by
  `hik_xml.c`; `camset_onvif.c`: Imaging, Media, Media2), a camera
  only ever asked in the protocol it was added with; written only when asked, read
  back after; an encoding change makes the channel connect again;
  `camset_enc.c`: what one encoding setting leaves of the others (power,
  smart codecs, VBR's bitrate by quality), pure.
  `cam_maint*.c`: what a camera is, its log, a newer firmware looked for
  (never installed), a reboot, its defaults, behind `cm_ops_t` (NETIP,
  Dahua's own, ISAPI).
- `src/core/plate*.c` — the licence plates the cameras read: the hub
  (one event per plate, look-alike matching, `plate.c`), the ONVIF
  analytics metadata track's documents (`plate_onvif.c`) and OpenIPC
  majestic's own feed (`plate_majestic.c`, field names not confirmed).
- `src/core/rtmp_*.c` — RTMP (`docs/rtmp.md`): the wire formats, pure
  (`rtmp_proto.c`), a connection (`rtmp_client.c`, over `vg_conn.c`: TCP or
  TLS through mbedTLS), the cameras' streams pushed to servers
  (`rtmp_push.c`, their sound as AAC through `aac_enc.c`, vo-aacenc).
- `src/core/key_req.c` — asking a camera for a keyframe when something
  waits for one (a tile, a server's client, a stream joined mid-GOP),
  rather than for its GOP to end: the limits per stream, the wire formats
  (RTCP PLI/FIR, NETIP 1562, ONVIF `SetSynchronizationPoint`), each
  driver's `keyframe` call, `hal_cap_force_idr` for local inputs
  (`docs/architecture.md`, keyframe requests).
- `src/core/ai_push.c` — a NETIP camera's AI push (XM's
  `OPIntelAnalysePushImg`): the subscription, the binary record (JPEG and
  JSON), the pairing of a detection's frame and target, pure;
  `ai_img.c` — those pictures kept in the images share of the recording
  disk (`vigil-images`, a day's index, a ring by day,
  `record.images_pct`; `docs/recording.md`, "Event images").
- `src/core/alarm.c` — the alarm rules (`docs/api.md`, Alarms): camera
  events and the recorder's own alarms matched with `alarm_rules`, their
  actions run from a worker through callbacks the app sets.
- `src/core/source/` — camera protocols behind `source_ops_t`: RTSP
  (`rtsp_client`, `rtp_depay`), NETIP, Dahua's private protocol
  (`source_dahua.c`; the packets and DHAV in `src/core/dahua_proto.c`, a
  connection in `dahua_ctl.c`), Hikvision (`source_hik.c`: RTSP plus ISAPI,
  `hik_proto.c`, `hik_isapi.c`; `docs/hikvision.md`), RTMP played from a server
  (`source_rtmp.c`; `docs/rtmp.md`), `capture:N`. A new protocol is one
  `source_<name>.c` listed in `source.c`.
- `src/hal/` — the platform contract, declarations only.
- `src/arch/` — what the core asks of the OS beyond POSIX, declarations
  in its headers and one implementation per OS chosen by CMake, so the core
  keeps no `#ifdef`: so far the threads' names (`vg_thread.h`; every
  thread names itself as it starts, `docs/architecture.md`, Threads),
  the recorder's vectored writes (`vg_io.h`) and waits and timers by the
  steady clock (`vg_wait.h`: never `time()` for how long something takes,
  nor `pthread_cond_timedwait` by the wall clock, which is set while vigild
  runs); also LVGL's AArch64 NEON
  ARGB8888 blends (`lv_blend_neon64.c`, LVGL's custom assembly).
- `src/compat/win32/` — POSIX where Windows (MinGW-w64) differs,
  `vg_w32.h` put in front of every file of vigil's own on a Windows
  build: the core stays POSIX with no `#ifdef` (`docs/windows.md`; so far
  the core and its unit tests build there, vigild does not yet).
- `src/platform/<name>/` — one HAL implementation per SoC family;
  `src/platform/hisilicon/common/` is shared by the HiSilicon SoCs: the
  display, the UI layer, and `hal_hi_mpp.c`, the whole HAL of hi3536dv100,
  hi3521a and hi3521dv100 (one MPP generation), each SoC's differences in its own
  `hi_soc.h`;
  `src/platform/molchip/`, Molchip's FY01: a chip of its own whose SDK has
  HiSilicon's calls under other names, so it builds on that `common/` and wraps
  what differs (`docs/platforms/fy01.md`);
  `src/platform/drm/` by the platforms that show a composed NV12 mosaic
  through DRM/KMS (the output, the UI plane, the tiles and the compositor
  thread; the platform brings the decoder and the 2D engine): `rockchip`
  (MPP, RGA) and `intel` (libavcodec's vaapi hwaccel, VA-VPP). On `intel`
  no stream is decoded on the CPU: one the GPU cannot take is refused;
  `src/platform/x86/` by the x86 platforms: `av_dec.c`, the decoder
  through libavcodec's hwaccel whatever the device (the platform opens
  it and takes each picture).
- `src/platform/a1/` — Ingenic's A1 NVRs on openingenic's `liba1media`: a
  hardware window of the display per tile instead of a composed mosaic
  (`vde_out.c`, one atomic commit a vertical blank; `docs/platforms/a1.md`).
- `src/platform/alsa/` — the cameras' sound through ALSA (libasound,
  `libasound2-dev`): `rockchip`, `a1` and `intel` (their HDMI/DP cards, the
  monitor's chosen by its ELD and connector; `$VIGIL_ALSA_DEVICE`
  overrides), `generic` optionally (`VIGIL_ALSA`, only where
  `$VIGIL_ALSA_DEVICE` names a device); `alsa_pick.c`, its choices,
  pure and unit-tested.
- `src/platform/afe/` — a DVR board's analog video decoder chips (Nextchip
  NVP61xx/NVP19xx, Techpoint TP2823) over I2C, SoC-neutral (`docs/afe.md`); its set-up
  tables are register facts generated from the vendor drivers' source
  (`scripts/afe/nvp_vendor.py`; never copied code) and the datasheets
  (`scripts/afe/nvp_tables.py`), `tools/afe_demo` drives it on a board;
  `afe_host.c`, the chips for a SoC's capture pipeline (signal thread,
  coax, picture), shared by the HiSilicon DVRs and Novatek's NA51068.
- `src/ui/` — the LVGL app (`docs/ui.md`): live view, menus, settings pages
  built from the schema; `theme.json` is the design tokens' source
  (`scripts/gen-theme.py` generates `theme_tokens.h` and `web/theme.css`).
- `src/app/` — `main.c`, the UI or headless loop, the UI's model
  (`ui_bridge.c`), mouse and keyboard input (`input_evdev.c`), and the
  zero channel's picture and input (`kvm.c`: LVGL's flushes over the
  platform's `hal_display_grab`, changed blocks as JPEGs from its own
  encoder, `jpeg_enc.c`).
- `src/api/` — the HTTP/WebSocket API (`docs/api.md`), its password check,
  vigil's users and groups (`users.c`) and the permission table; the web
  interface on port 80 (`web.c`, `docs/web.md`: the API's handlers as each
  session's user, the live view's fMP4 in `web_live.c`, plain HTML/JS pages
  in `src/api/web/`, built in), whose zero channel reaches the screen only
  through `kvm.h`; the ONVIF server and
  WS-Discovery responder (`onvif.c`, `docs/onvif.md`; its wire formats in
  `src/core/onvif_proto.c`).
- `src/sys/` — looking after the system vigild runs on (`docs/management.md`):
  interfaces, time zone and NTP, host name, disks (with SMART and a surface
  scan), network storage, mail and DDNS through curl, and `mgmt.c`, the jobs and timers both front ends use;
  `mgmt_backup.c`, where backups may go; `mgmt_p2p.c`, the camex clients of
  the P2P networks (`docs/p2p.md`); `mgmt_reboot.c`, the scheduled reboot
  (its clock, pure, in `src/core/autoreboot.c`); `wdog.c`, the hardware
  watchdog, fed while the threads that beat in `src/core/health.h` turn.
  Linux, outside the POSIX-only core; every file and command goes through
  `sys.h` (a root prefix and replaceable actions), so `test_sys` runs it all
  on a fake system.
- `i18n/strings.tsv` — the menus' languages (`docs/i18n.md`): every text
  of the screen and the web in English, Spanish, Portuguese, Russian and
  Chinese; new
  texts are marked `_("...")` in C and `T('...')` in the web's JavaScript,
  then `scripts/i18n.py update` and a translation in each column (ctest
  `i18n` fails without). Whole sentences, never words glued together.
- `cmake/platforms/<name>.cmake` — sources, includes, libraries per platform.
- `scripts/` — board bring-up (HiSilicon module staging, Rockchip library build).
- `tests/` — `test_core.c` unit tests, `test_api.c` (password check),
  `test_kvm.c` and `web_test.py` (the zero channel), `webui_test.py`
  (the web interface, with Chrome when there is one), `webui_fit.py` (its
  texts fit, in every language), a NETIP
  camera emulator, a Dahua one (`dahua_server.py`, `dahua_test.py`), a GStreamer RTSP server, the scripts that run `vigild`
  against them, `api_test.py` (the API end to end), and `test_ui.c` with
  `ui_compare.py` (the UI headless, screenshots against `tests/ui/*.png`;
  `live_search_shots.sh`: a search on the Channels page filling as fake
  devices answer, real discovery underneath, for looking at).
- `docs/` — architecture, the UI, the management pages, porting guide, one
  page per platform.

## Build

```sh
# host (generic platform) + tests; needs libyaml-dev and libmbedtls-dev
cmake -B build && cmake --build build -j && (cd build && ctest --output-on-failure)

# hi3536dv100, against the SDK (static) or the firmware's headers + shared libs
cmake -B build-hi3536 --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-gnueabi- \
      -DVIGIL_PLATFORM=hi3536dv100 -DHI3536DV100_SDK=<sdk root>
#   or -DHI3536DV100_INCLUDE_DIR=<headers> -DHI3536DV100_LIB_DIR=<dir with libmpi.so>

# Windows x86-64 (the core and its unit tests so far; docs/windows.md)
scripts/windows/build-deps.sh /opt/w64
cmake -B build-win --toolchain cmake/toolchains/mingw.cmake -DVIGIL_WIN_DEPS=/opt/w64 && cmake --build build-win -j

# rockchip, natively on the board, after sudo scripts/rockchip/build-deps.sh
cmake -B build -DVIGIL_PLATFORM=rockchip && cmake --build build -j
```

The per-platform pages under `docs/platforms/` have the full steps, including
loading the HiSilicon kernel modules and the hi3520dv200 musl toolchain.

## Tests

`ctest` in a generic build runs the unit tests and end-to-end runs of `vigild`
against `tests/netip_server.py` and `tests/rtsp_server.py` (skipped without the
GStreamer RTSP server), including misbehaving-server cases; the end-to-end tests
decode the recordings with ffmpeg. They record into the build tree with
`record.allow_rootfs` on: `vigild` records only onto a disk, and refuses
`/tmp` where it is tmpfs. `api_e2e` drives the HTTP/WebSocket API of a
running `vigild`. `ui_screens` runs the UI on an in-memory display and
compares screenshots with `tests/ui/*.png`; after an intended change to the
look, regenerate them (`UPDATE=1 ctest -R ui_screens`) and commit them. A
parser or protocol change comes with a test in `tests/test_core.c` that
fails without it.

CI (`.github/workflows/ci.yml`): the generic build + ctest on x86, a
compile-only Rockchip build on an arm64 runner, compile-only Intel and
Xiongmai builds on x86, a compile-only Windows build (MinGW-w64) of the core and
its unit tests, and the unit tests (with the RTSP server's end-to-end run)
under AddressSanitizer and UBSan. The HiSilicon platforms are not
built in CI (the SDK is not redistributable here); cross-build them locally
before pushing a change that touches them.

## Verifying on hardware

Platform changes are verified on a board, and the pull request names the board
and shows the output of that run (`vigild` log, `/proc/umap/vdec` and
`/proc/umap/vpss` counters on HiSilicon, an HDMI capture or a writeback
snapshot). The checklist is in `docs/porting.md`, "Verify".

- **Never write hardware evidence you did not observe.** If a change has not
  run on a board, say so plainly in the pull request.
- The status column in `README.md` and the "Verified" sections of the platform
  pages state only what has been run. Unverified work is tracked as issues.

## Workflow

`main` is protected: changes land through pull requests with the `CI` and
`qodo-gate` checks green. Qodo reviews every pull request; answer each of its
threads (fix it, or decline with a reason) and resolve it, then comment
`/review` for a fresh pass. Pull requests are squash-merged. Keep one pull
request open at a time; multi-step work lands step by step.

Commit messages: an imperative summary line, a body that says why. No
AI-assistant footers in commits or pull request descriptions. Comments in the
code explain *why* (a hardware quirk, a measured limit, a field failure), not
what the next line does.

## Relationship to other OpenIPC repositories

- **OpenIPC/firmware** provides the board side: `load_hisilicon` loads the MPP
  modules, and the SDK's shared libraries ship with
  `hisilicon-osdrv-hi3536dv100`. vigil needs `open_vdec` loaded with
  `VBSource=1`, because it sizes a private picture pool per decoder from the
  SPS; one common pool for every camera does not fit the 128 MiB MMZ.
- **OpenIPC/openhisilicon** builds the hi3536dv100 kernel modules (`open_*.ko`)
  and carries the SDK headers the firmware build compiles vigil against.
  Revision-2 Hi3536DV100 chips need `open_vdec` with the SDK module's
  chip-revision check bypassed; without it, decoding silently never starts.
- **LVGL** (`third_party/lvgl`, v9.2.2), **cJSON** (`third_party/cJSON`,
  v1.7.19) and **CivetWeb** (`third_party/civetweb`, a master commit after
  v1.16: v1.16 lacks later security fixes) are submodules; clone with
  `--recursive`. So is **hevc-wasm** (`third_party/hevc-wasm`, OpenIPC's,
  MIT; its `de265.wasm` is libde265's, LGPL-3.0): the web interface's
  software H.265 decoder, served from vigild (`VIGIL_WEB_HEVC`). **libyaml** (MIT) comes from the system (`libyaml-dev`; on
  OpenIPC images with `yaml-cli`), and so does **libmbedcrypto** (mbedTLS,
  Apache-2.0: `libmbedtls-dev`; on OpenIPC images `mbedtls-openipc`), the
  AES-GCM that seals the passwords in vigil's files (`src/core/secret.c`,
  `docs/security.md`). Optional, from the system too: **libmbedtls** and **libmbedx509**
  (the same package) for `rtmps://`, and **vo-aacenc** (Apache-2.0,
  `libvo-aacenc-dev`; on OpenIPC images `vo-aacenc`) for the RTMP pushes'
  AAC (`docs/rtmp.md`). A new setting is a row in `src/core/config_schema.c`, not
  hand-written JSON code.
