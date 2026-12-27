# Hikvision devices

vigil takes a Hikvision camera, NVR or DVR (and its OEMs' devices) as
`protocol: hikvision`: the video and sound over the device's RTSP, the rest
over ISAPI, its HTTP API, found on the network by SADP. Hikvision's own SDK
protocol on TCP 8000 is not used; why is below.

Not yet run against a real device: every part is tested against the
formats quoted from the sources below and against a fake device in
`tests/test_hik.c`.

## What goes over what

| Feature | Transport | Where |
|---|---|---|
| Discovery | SADP: UDP multicast 239.255.255.250:37020 | `hik_proto.c`, `discovery.c` |
| Video, main and sub-stream, with sound | RTSP on 554: `/Streaming/Channels/{(N+1)*100+1}` main, `…2` sub (`101`, `102` for channel 0) | `source_hik.c` over `source_rtsp.c` |
| Events (motion, video loss, tamper, line, intrusion, alarm input, face, human, vehicle) | ISAPI `GET /ISAPI/Event/notification/alertStream`: a multipart stream of `EventNotificationAlert` | `hik_isapi.c`, `source_hik.c` |
| PTZ: pan, tilt, zoom, presets (go, set, remove, list), patrols (tours) | ISAPI `/ISAPI/PTZCtrl/channels/N/…` | `ptz_hik.c` |
| Snapshots | ISAPI `GET /ISAPI/Streaming/channels/N01/picture` (`N02` for the sub-stream) | `snapshot.c` |
| Clock (`time_sync`) | ISAPI `GET`, then `PUT /ISAPI/System/time`, in the device's own time zone | `source_hik.c` |
| A keyframe at once (a stream joined mid-GOP, a viewer waiting; `key_req.h`) | ISAPI `PUT /ISAPI/Streaming/channels/N01/requestKeyFrame` (`N02` for the sub-stream); a device that answers it is not supported is not asked again | `source_hik.c` |
| Channel names | ISAPI `/ISAPI/ContentMgmt/InputProxy/channels` (NVR), `/ISAPI/System/Video/inputs/channels` | `source_hik.c` |
| Login | HTTP Digest (Basic when the device asks for it); a lock (`userCheck`, `lockStatus`, `unlockTime`) or tries left reported, not retried | `hik_isapi.c` |

ISAPI runs on `snapshot_port` (default 80). NVR channels are the device's
(an IP channel N+1 is passed on to its camera by the NVR).

Not supported:

- **The SDK protocol (TCP 8000).** See below.
- **Talk** (ISAPI `TwoWayAudio`): not implemented yet; the device's sound
  comes in over RTSP.
- **The camera's own settings and what it detects** (IPC Settings, Detection):
  not implemented yet over ISAPI, and ONVIF is not asked instead.
- **Focus and iris**: ISAPI keeps them under the video input, not PTZCtrl,
  and not on every model.
- **Changing a device's address or activating it**: SADP's set and
  activate need the device's password in a form only Hikvision's tool
  makes; a device that says it is not activated is listed but not added.

## The SDK protocol on TCP 8000

Port 8000 is the port Hikvision's own clients (iVMS-4200, Hik-Connect's
LAN mode, NVRs adding Hikvision cameras) use. No open implementation of it
exists that we could find; every client that speaks it does so through
Hikvision's closed HCNetSDK library:

- Hikvision's own NVR/DVR communication matrix lists 8000 as the "SDK
  Service Port", RSA-protected:
  [Hikvision NVR and DVR Communication Matrix](https://assets.hikvision.com/prd/public/all/doc/m000007984/Hikvision-NVR-and-DVR-Product_Communication-Matrix_Baseline_20200429.pdf).
- A security write-up that worked on the protocol found its logic inside
  HCNetSDK.dll, not documented anywhere:
  [Skylight Cyber, "Neighbourhood Watch"](https://skylightcyber.com/2023/09/14/neighbourhood-watch-hikvision-intercom-eavesdropping/).
- Open clients load HCNetSDK rather than speak the protocol:
  [hikconnect-go](https://github.com/anthony9981/hikconnect-go),
  [estatemate-minmoe PR #70](https://github.com/barikblog/estatemate-minmoe/pull/70).
- SADP's `CommandPort` is that SDK port:
  [keeppeek issue #94](https://github.com/xnorpx/keeppeek/issues/94).

Its login is encrypted with keys the device and the SDK negotiate, and
the format of everything after it has no public description. Writing it
from scratch means reverse engineering HCNetSDK and checking each message
on real devices, and without one at hand it cannot be confirmed. ISAPI
and RTSP cover everything vigil needs and are documented by Hikvision, so
vigil uses them; the SDK port a device reports is shown in discovery
(`ports.hikvision_sdk`) and nothing more.

## SADP

A `Probe` to 239.255.255.250:37020:

```xml
<?xml version="1.0" encoding="utf-8"?><Probe><Uuid>…</Uuid><Types>inquiry</Types></Probe>
```

Devices answer with a `ProbeMatch` sent to the same group (so vigild binds
37020 and joins the group on each interface): `DeviceType`,
`DeviceDescription`, `DeviceSN`, `CommandPort` (the SDK port), `HttpPort`,
`MAC` (`aa-bb-…`), `IPv4Address`, `IPv4SubnetMask`, `IPv4Gateway`, `DHCP`,
`AnalogChannelNum`, `DigitalChannelNum`, `SoftwareVersion`; newer
firmware adds `Activated`, `DeviceName` and `SDKOverTLSPort`.

Sources: [sergei.nz, reverse engineering the SADP tool](https://sergei.nz/reverse-engineering-hikvision-sadp-tool/),
[MatrixEditor/hiktools](https://github.com/MatrixEditor/hiktools).

## ISAPI details

- `EventNotificationAlert`: `eventType`, `eventState` (`active`,
  `inactive`), `channelID` or `dynChannelID` (none on a camera).
  A `videoloss` `inactive` comes about every 10 s as the stream's
  keep-alive; vigil drops it and reconnects after 90 s of silence. Motion
  is sent as `active` again and again while it lasts and, on some
  firmware, never as `inactive`: vigil reports each as a pulse.
- `timeZone` is POSIX: `CST-8` is UTC+8. vigil writes the local time in
  the device's own zone and never changes the zone.
- A refusal is a `ResponseStatus` with `statusCode` and `subStatusCode`
  (`notSupport` → unsupported, not retried).
