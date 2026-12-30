# Generic (any Linux host)

`VIGIL_PLATFORM=generic` is the default. It has no media hardware: no
decoder, no display, no capture inputs. `vigild` connects to the cameras,
records their streams without re-encoding, and prints each channel's status
to the log instead of drawing a UI.

It serves three purposes:

- **CI and development**: the whole core (protocols, normalizer, recorder)
  builds and runs its tests on an ordinary x86 machine.
- **A plain recorder** on any Linux server, VM or cloud instance. The CPU
  only copies compressed data, so the cost per camera is small.
- **Proof that the core needs no hardware**. If something in `src/core`
  stops building here, it has picked up a platform dependency.

## Build and test

```sh
git clone --recursive <repo> vigil && cd vigil
cmake -B build && cmake --build build -j
(cd build && ctest --output-on-failure)
```

Building needs CMake, libyaml (`libyaml-dev`) and mbedTLS's libmbedcrypto
(`libmbedtls-dev`, 2.28 or 3.x); libasound (`libasound2-dev`) is optional
([Sound](#sound)). The end-to-end tests need Python 3 and
ffmpeg (and `python3-cryptography` to open the sealed passwords they check;
without it those checks are skipped). The RTSP tests also need
the GStreamer RTSP server. On Debian/Ubuntu:

```sh
apt install cmake libyaml-dev libmbedtls-dev ffmpeg python3-cryptography python3-gi gir1.2-gst-rtsp-server-1.0 \
    gstreamer1.0-plugins-ugly gstreamer1.0-plugins-good gstreamer1.0-plugins-bad
```

Without the GStreamer server, the RTSP tests are reported as skipped.

## Run

```sh
mkdir -p ~/rec
./build/vigild -o ~/rec -S 300 -K 0 \
    -c rtsp://user:pass@cam1/stream=0 \
    -c 'netip://admin:@dvr:34567/?ch=1&stream=extra'
```

| Option | Meaning |
|---|---|
| `-f FILE` | The configuration file (default `/etc/vigil.yaml`; JSON when the name ends in `.json`; see [api.md](../api.md)) |
| `-c URL` | A camera, repeated for each one, in tile order; replaces the file's cameras. Given as older files' URLs: `rtsp://user:pass@host[:554]/path`, `netip://user:pass@host[:34567]/[?ch=N&stream=main\|extra]`, `dahua://user:pass@host[:37777]/[?ch=N&stream=main\|sub]`, `capture:N`; the user and password as written, so one with `/`, `?` or `#` goes in the file, where a camera is its `protocol`, `host`, `port`, `user`, `password` ([api.md](../api.md#the-configuration-file)) |
| `-o DIR` | Where to record; `none` disables recording (default: `record.path` from the file, which is empty — no recording — unless set) |
| `-S SECS` | Segment length, 10..3600 (default 60) |
| `-K N` | Segments kept per camera, 0..64 (default 3; 0 keeps all, limited only by the free-space reserve) |
| `-t SECS` | Exit after SECS seconds (default: run until SIGINT/SIGTERM) |
| `-s` | Log to syslog (tag `vigil`, facility daemon) instead of stderr, including what the platform and vendor libraries print |
| `-w OUT` | Write the configuration (the file with the options applied) to OUT and exit: YAML, or JSON when OUT ends in `.json`; `-` prints it |

Options override the configuration file for that run. The same settings,
and the HTTP API that reads and changes them while `vigild` runs (on port
8080 unless `api.listen` says otherwise), are described in
[api.md](../api.md).

Recordings are named `CAM<n>_<YYYYmmdd>_<HHMMSS>.h264` or `.h265`. They
are raw elementary streams that ffmpeg and VLC play directly, and that
`ffmpeg -i … -c copy out.mp4` puts into a container.

## Sound

Built with libasound (`libasound2-dev`; `-DVIGIL_ALSA=OFF` leaves it out,
and without it the build is as before), the generic platform plays the
camera heard (`vigild -a CH`, the API) through ALSA, the same code as
`rockchip` and `intel` (`src/platform/alsa/`), but only where
`$VIGIL_ALSA_DEVICE` names a device (`default`, `plughw:0,0`, …): it has
no screen whose card it could pick, and a host's sound card stays out of
every other run (the tests', a server's). Volume and mute are
`display.hdmi_volume` and `hdmi_mute`, a gain on the PCM.

`tests/alsa_test.py` (`alsa_e2e`, in a build with ALSA) plays a camera's
1 kHz tone into alsa-lib's `file` plugin over the `null` device and checks
the tone, its length, volume 50 at a quarter of the amplitude, mute, and
that vigild stops in time.

## NETIP emulator

`tests/netip_server.py` is a minimal NETIP camera that serves an H.264 or
H.265 file. It is useful for trying vigil, or another NETIP client,
without an XM camera:

```sh
# terminal 1: the emulated camera (stop it with Ctrl-C)
python3 tests/netip_server.py tests/data/testsrc_640x360.h264 --port 34567
# terminal 2, from the repository root
./build/vigild -t 20 -c netip://admin:@127.0.0.1:34567/
```

## On a stock Molchip MC6830 NVR (BestIP BN-801 PoE)

The BestIP BN-801 PoE (board marking `NVR3016-8POE-V2.1`) runs a Molchip
MC6830 (a Fullhan company; the device tree says `arm,molchip,fy01`): two
Cortex-A7, 280 MB of RAM, 32 MiB SPI NOR, 16 IP channels, 8 PoE ports, one
SATA disk. Its stock firmware is Linux
4.9.138 on uClibc with a SquashFS rootfs: the vendor's `nvr_main` (Qt UI,
Boa web server on 80, RTSP on 554, ports 443 and 5000) and a JFFS2 data
partition. `vigild` runs there as the generic platform beside `nvr_main`:
built statically with a musl cross-toolchain (Bootlin `armv7-eabihf`, static
libyaml and libmbedcrypto: `-DVIGIL_PLATFORM=generic -DVIGIL_TLS=OFF
-DVIGIL_ALSA=OFF`) and installed into the stock rootfs.

Three things matter on this device:

- **The stock application keeps its ports.** Stop every network server
  `vigild` starts by default except the API: with 80, 554, 8899 or 34567
  taken, `nvr_main` dies on `rtspSLib bind error` and is restarted in a
  loop:

  ```yaml
  api:
    listen: 8080
  web:
    enabled: false
  netip_server:
    enabled: false
  onvif_server:
    enabled: false
  rtsp_server:
    enabled: false
  ```

- **A password file for the system account.** The stock rootfs ships
  `/etc/passwd` without `/etc/shadow`, and the API checks `api.user`
  (`root`) in `api.shadow` (`/etc/shadow`): add the root `crypt(3)` hash
  there and Basic login works; without the file every request is a 401.

- **Recording goes to the SATA disk.** As everywhere, the recorder writes
  only onto a mounted disk, never into the rootfs or RAM; mount the disk
  and point `record.path` at it.

The stock web UI (`POST /api/upgrade/upgrade-file`) accepts the vendor's FLS
container: a 272-byte header — `"MC6830"` in the first bytes, then six
40-byte entries (`name[32]`, `offset` u32, `size` u32; entry 1 is
`MC6830BDBASE.bin` on the BitDog platform, `MC6830ALBASE.bin` otherwise) —
followed by the images and a `version` file with their MD5s (`COREMD5`,
`BASEMD5`, …). Replacing the rootfs image in it installs a custom `vigild`
rootfs through the stock web interface itself.

A whole-flash dump of the recorder boots unmodified in
[OpenIPC/qemu-bench](https://github.com/OpenIPC/qemu-bench)'s `fy01` machine
(two Cortex-A7, SPI NOR `flash-type=mx25l25635f`): the vendor application,
its web interface, telnet and `vigild` all come up there, a way to try an
image before touching the recorder.
