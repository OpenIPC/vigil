# vigil

Open-source DVR/NVR software for cheap recorder hardware running
[OpenIPC](https://openipc.org). It shows cameras on HDMI with a
mouse and keyboard UI and records their streams to disk. One code base
runs on HiSilicon, Rockchip, SigmaStar and Novatek boards and on x86 boxes with Intel
graphics; plain Linux / cloud hosts are part of the design.

- **Network cameras** over RTSP, Xiongmai NETIP (DVRIP) or Dahua's own
  protocol (TCP 37777), H.264 and
  H.265. They are recorded without re-encoding on every platform, and
  decoded in hardware for display where the board has a decoder and a
  display (see the table below). Multi-window views show the cameras'
  sub-streams (an RTSP camera's `sub_path`, derived for NETIP and Dahua), full screen the main stream;
  recording always takes the main stream.
- **Local analog inputs** on DVR boards: shown, then encoded in hardware
  for recording.
- **Recording** into segments that play on their own, with a free-space
  reserve: the oldest recordings are deleted when the disk fills up. Only
  onto disks (SATA, USB) and network shares, each set to Record in the
  Disk Manager and recorded into a directory of its own: never onto the
  root filesystem (a board's flash) or RAM.
- **Configuration** in one YAML file (`/etc/vigil.yaml`, like majestic's,
  every setting explained in
  [docs/vigil.example.yaml](docs/vigil.example.yaml)) and an
  **HTTP/WebSocket API** to read and change it while video keeps running,
  with live status and events; login with the system account
  ([docs/api.md](docs/api.md)). Passwords in the files are sealed with a
  key of the board's own ([docs/security.md](docs/security.md)).
- **On-screen UI** with a USB mouse and/or keyboard: a full-screen live
  view (1 to 64 windows, as many as the platform shows) with page arrows at
  the screen's edges and double-click full screen; on each tile the
  camera's name, REC and event icons, and its state when there is no
  picture (offline, authentication error, ...); a "+" on an empty channel
  to add a camera there; a clock, a context menu, an auto-hiding navigation
  bar, a channel info page, a compact on-screen keyboard, and settings
  pages built from the same schema as the API ([docs/ui.md](docs/ui.md)).
- **Zero channel**: that screen, live, in a browser at `http://<recorder>/`,
  with its mouse and keyboard, for users given the `remote` permission
  ([docs/api.md](docs/api.md#zero-channel)).
- **RTSP server**: every camera's main and sub-stream to a VMS, VLC or
  another recorder at `rtsp://<recorder>/ch1/main`, as the camera sends it
  (no re-encoding), over TCP or UDP, starting at once at a keyframe, with
  Digest logins of vigil's users; and the recordings from a time
  (`?start=`), with seeks, speeds and ONVIF's replay extensions
  ([docs/rtsp.md](docs/rtsp.md)).
- **ONVIF server**: VMS and other recorders find the recorder by
  WS-Discovery and get a profile per camera and stream (media and media2,
  H.265 too) with its RTSP address, logging in as vigil's users; Profile G
  recording search and replay ([docs/onvif.md](docs/onvif.md)).
- **NETIP server**: Xiongmai's own clients (CMS, VMS, XMEye on the LAN)
  find the recorder by XM's search and show its cameras live, both
  streams, as vigil's users ([docs/api.md](docs/api.md#netip-server)).

## Platforms

| Platform | Hardware | Role | Status |
|---|---|---|---|
| [`hi3536dv100`](docs/platforms/hisilicon.md#hi3536dv100-nvr) | HiSilicon Hi3536DV100 NVRs | decode + HDMI + record | verified on hardware |
| [`rockchip`](docs/platforms/rockchip.md) | RK3588 (Orange Pi 5 / 5 Plus, …) | decode + HDMI + sound + record | verified on hardware (HDMI monitor, unplug and replug, headless); the HDMI sound (ALSA) compiled only, not yet on hardware |
| [`hi3520dv200`](docs/platforms/hisilicon.md#hi3520dv200-nvr-and-a-dvr-with-analog-inputs) | HiSilicon Hi3520DV200 NVRs and DVRs | decode (H.264) + HDMI; analog capture + encode | NVR verified on hardware; DVR: 4x AHD 720P capture, display and encoding verified through the vendor's NVP6134 driver; vigil's own chip driver, the other formats, hybrid, sub-streams, snapshots and recording of the inputs not yet |
| [`hi3521a`](docs/platforms/hisilicon.md#hi3521a-hi3521a-and-hi3520dv300) | HiSilicon Hi3521A and Hi3520DV300 NVRs and DVRs | decode (H.264) + HDMI/VGA; analog capture + encode | experimental: cross-built, UI in qemu only; nothing on hardware |
| [`hi3521dv100`](docs/platforms/hisilicon.md#hi3521dv100-hi3521dv100-and-hi3520dv400) | HiSilicon Hi3521DV100 and Hi3520DV400 NVRs and DVRs | decode (H.264, H.265) + HDMI/VGA; analog capture + encode | experimental: cross-built, UI in qemu only; nothing on hardware |
| [`hi3521dv100`, model `hi3536cv100`](docs/platforms/hisilicon.md#hi3536cv100-nvr) | HiSilicon Hi3536CV100 NVRs | decode (H.264, H.265) + HDMI/VGA | experimental: cross-built; in qemu the decoders decode, no VPSS there to show them; nothing on hardware |
| [`intel`](docs/platforms/intel.md) | x86 boxes with Intel graphics (Celeron J6412, …) | decode (GPU) + HDMI + sound + record | verified on hardware (J6412 and i3-N300: four cameras decoded on the GPU, composed, recorded, shown on the monitor with the UI and the mouse pointer); up to 36 cameras run only on an earlier revision ([intel.md](docs/platforms/intel.md)); the HDMI/DP sound (ALSA) compiled only, not yet on hardware |
| [`sigmastar`](docs/platforms/sigmastar.md) | SigmaStar SSR621Q NVRs (infinity2m) | decode + HDMI/VGA + record | experimental, qemu only |
| [`novatek`](docs/platforms/novatek.md) | Novatek NT98321/NT98323 (NA51068) and NT98331/NT98332 (NA51103) DVRs/NVRs, through HDAL | decode + HDMI + sound (HDMI, line out) + record; NA51068 DVRs' analog inputs live | experimental: runs on an NT98321 DVR and an NT98332 NVR; their sound plays into both outputs and nobody has listened to it yet |
| [`xiongmai`](docs/platforms/xiongmai.md) | Xiongmai XM8536D and XM8536E NVRs | HDMI/VGA menus + sound + record; H.265 and H.264 cameras live in the tiles, B pictures included, NVR snapshots at full size (seen on an XM8536E; the XM8536D's decoder has known faults, #100) | experimental |
| [`a1`](docs/platforms/a1.md) | Ingenic A1 NVRs (A1N, A1NT, A1X, A1L, A1A), on the mainline kernel's open drivers | decode (H.264, H.265) + HDMI/VGA + sound (HDMI) + record | experimental, qemu only |
| [`fy01`](docs/platforms/fy01.md) | Molchip MC6830 NVRs (FY01; the MC6630 DVRs' analog inputs not) | decode (H.264, H.265) + HDMI/VGA + sound (HDMI) + record | experimental, qemu only |
| [`generic`](docs/platforms/generic.md) | any Linux host | record (+ sound through ALSA, optional) | CI-tested |

## Quick start (any Linux host)

```sh
git clone --recursive https://github.com/OpenIPC/vigil && cd vigil
sudo apt install cmake libyaml-dev libmbedtls-dev   # Debian/Ubuntu
cmake -B build && cmake --build build -j && (cd build && ctest)
./build/vigild -o /tmp/rec -c rtsp://user:pass@camera/stream -c netip://admin:@dvr:34567/
```

`-c` takes a camera as a URL for a quick run. Or put the cameras in a
configuration file ([example](docs/vigil.example.yaml)), each as its
protocol, host, port, user and password, which may hold any character,
and run `vigild -f vigil.yaml`;
then `curl -u root:PASSWORD http://localhost:8080/api/v1/status`.

For a board, see its page under [docs/platforms](docs/platforms/).

## Documentation

- [Architecture](docs/architecture.md): how the code is split into core,
  protocol sources, HAL and platforms, and how a stream flows through it.
- [Configuration and HTTP API](docs/api.md): the configuration file, the
  endpoints, the WebSocket, authentication and password redaction.
- [RTSP server](docs/rtsp.md): the cameras' streams and their recordings to other clients.
- [P2P](docs/p2p.md): joining Camex networks, OpenIPC's own tunnel, to reach the
  recorder from elsewhere.
- [RTMP](docs/rtmp.md): the cameras' streams pushed to YouTube, Twitch or a media
  server, and cameras played from an RTMP server.
- [Recording](docs/recording.md): the design of how video is stored, indexed, played and exported.
- [ONVIF server](docs/onvif.md): what VMS see, logins and permissions,
  the recordings (Profile G), WS-Discovery.
- [Credentials](docs/security.md): where passwords are kept, the key that
  seals them, what it protects and what it does not.
- [On-screen UI](docs/ui.md): screens, data binding, schema-driven
  settings, design tokens, mouse and keyboard input, headless tests.
- [Adding a platform](docs/porting.md): what a new SoC family has to
  implement.
- [Analog front end](docs/afe.md): the DVR boards' video decoder chips,
  what each takes and how they are set.
- Platforms: [HiSilicon](docs/platforms/hisilicon.md),
  [Rockchip](docs/platforms/rockchip.md),
  [Intel](docs/platforms/intel.md),
  [SigmaStar](docs/platforms/sigmastar.md),
  [Novatek](docs/platforms/novatek.md),
  [Xiongmai](docs/platforms/xiongmai.md),
  [Ingenic A1](docs/platforms/a1.md),
  [Molchip FY01](docs/platforms/fy01.md),
  [generic](docs/platforms/generic.md).

## License

GPL-3.0-or-later. [LVGL](https://lvgl.io), [cJSON](https://github.com/DaveGamble/cJSON)
and [CivetWeb](https://github.com/civetweb/civetweb) (all MIT) are included
as submodules; [libyaml](https://github.com/yaml/libyaml) (MIT) and
[mbedTLS](https://github.com/Mbed-TLS/mbedtls)'s libmbedcrypto (Apache-2.0)
are used from the system.
Vendor SDKs, libraries and kernel modules are not part of this repository.
They are used from wherever you keep them.
