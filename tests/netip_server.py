#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Minimal NETIP (Xiongmai DVRIP) camera emulator for vigil's tests.

Serves an Annex-B H.264/H.265 file in a loop as live video:
login (msgid 1000, "sofia" password hash), keepalive (1006 -> 1007),
the channel's name (ChannelTitle, 1048 -> 1049), OPMonitor Claim
(1413 -> 1414) and Start (1410), then media as msgid 1412 messages
carrying 0x1FC (I-frame) / 0x1FD (P-frame) frames, split over several
messages like real devices do. The I-frame header says --width and
--height the way XM cameras do: width/8 and height/8 in a byte each, their
bits 8-9 in the codec byte's high nibble (0x13: H.265, 2048 or more wide).

    netip_server.py FILE [--port 34567] [--user admin] [--password ''] [--fps 25]
                    [--width 640 --height 360] [--title NAME] [--title-objects]
                    [--chatty] [--stall] [--video-frames N] [--no-title]
                    [--alarm-script S] [--alarm-ctl PORT] [--alarm-refuse] [--drop-after SECS]
                    [--ptz-log FILE] [--no-ptz] [--snapshot FILE] [--snap-mode M]
                    [--sub-file FILE [--sub-fps N]]
                    [--detect KIND] [--detect-log FILE] [--detect-stubborn]
                    [--audio pcma|pcmu|aac|opus] [--audio-rate 8000] [--audio-code N]
                    [--talk-wav FILE] [--talk-log FILE] [--talk-codec alaw|ulaw] [--no-talk]
                    [--ai KINDS] [--ai-ctl PORT] [--ai-msgid N] [--ai-split N]
                    [--camset KIND] [--camset-log FILE] [--camset-stubborn]
                    [--camset-refuse NAME] [--camset-dual] [--update KIND]
                    [--clip-h265 FILE] [--clip-d1 FILE]
                    [--gop N] [--mid-gop] [--iframe-req answer|ignore|refuse]

Keyframes: --gop N sends the file's keyframes as I-frames only N frames
apart at least (the others are left out: a camera with a long GOP), and
--mid-gop starts each stream halfway into the file, past its first
keyframe, as a camera joined mid-GOP. The force-I-frame message (1562,
the channel in header byte 12, the stream in byte 13: XM's OPForceIframe)
makes the next frame sent the file's next keyframe and is answered 1563
{"Ret": 100} (--iframe-req answer, the default); ignore: neither (an old
firmware), refuse: 1563 {"Ret": 101}. Each is said on stdout
("netip_server: keyframe asked ch0 stream 0").

Audio: --audio interleaves 0x1FA frames with the video, as XM cameras do
(u8 codec 14 G.711A / 10 G.711U / 26 AAC in ADTS / 0x30 Opus, vigil's own;
u8 rate code 2 = 8000, 4 = 16000, 9 = 48000; u16 length): a 1 kHz tone
for G.711, tests/data/tone_16k.aac and tone_48k.opus otherwise.
--audio-code sends another codec byte (a codec vigil does not take).

Talk (the camera's speaker, XM's OPTalk): SystemFunction (1360) says
PreviewFunction.Talk and TalkAudioFormat (1360) the --talk-codec;
OPTalk Claim (1434 -> 1435) and Start (1430 -> 1431) take the speaker,
which one client has at a time (Ret 503 for another); 1432 messages
carry 0x1FA frames of G.711 at 8 kHz; Stop (1430) or the connection
closing gives it back. What it heard goes into --talk-wav (16-bit mono
8 kHz, every session after the other, written at each end) and a JSON
line a session into --talk-log (peer, bytes, frames, codec bytes seen).
--no-talk: SystemFunction says Talk false and OPTalk is answered Ret 607
(majestic without talk).
A claim for the sub-stream (StreamType "Extra") gets --sub-file when it is
given (at --sub-fps, 25 by default), else FILE as the main stream does;
--sub-stall: no video on it (a session without pictures, as an analog
input's without a sub-stream encoder).

Alarms: a client that sends AlarmSet (1500) is answered 1501 and pushed
AlarmInfo (1504) messages, {"AlarmInfo": {"Channel", "Event", "StartTime",
"Status"}, "Name": "AlarmInfo", "SessionID"}, as XM devices do:
  --alarm-script S  after each AlarmSet, the script "SECS:Event:Status[:Channel],..."
                    (Status Start, Stop or "-" for none), timed from the AlarmSet
  --alarm-ctl PORT  UDP on 127.0.0.1: each datagram "Event Status [Channel]" goes
                    to every client that asked for alarms
  --alarm-refuse    answer AlarmSet with Ret 103 and push nothing
  --drop-after SECS the first connection that asks for alarms is closed SECS
                    after it does (a camera rebooting: the client reconnects and
                    must ask for them again)

Snapshots: OPSNAP (1560, {"OPSNAP": {"Channel": N}}) is answered 1561 with
a JPEG as the body (python-dvr's snapshot(), XM's NET_SNAP_RSP):
  --snapshot FILE   the JPEG to answer with (default: tests/data/snapshot_640x360.jpg)
  --snap-mode M     one (the JPEG in one message), split (8 KiB messages, the
                    header's total/current packet bytes counting them), framed
                    (a 0x1FE media frame header with the length, then the payload
                    over messages), refuse (1561 {"Ret": 103}), silent (no answer)

PTZ (OPPTZControl, 1400 -> 1401 Ret 100): a simulated head. A Direction*
or Zoom* command with Preset 65535 (or 0) starts moving at its Step (pan
and tilt 4 degrees a second per Step, zoom 0.5x a second), the same
command with Preset -1 stops it; Set/Goto/ClearPreset keep a table of
positions; Start/StopTour are recorded. --ptz-log appends one JSON line
per command: time, peer, Command, Channel, Preset, Step, Tour and the
position after it. --no-ptz answers Ret 607 (majestic without PTZ).

Detection settings (XM's configuration, ConfigGet 1042 / ConfigSet 1040,
and SystemFunction over 1360): Detect.MotionDetect (Enable, Level 1..6, an
18-row Region of hex masks, an EventHandler), Detect.HumanDetection
(Enable, Sensitivity 1..3, four PedRule slots of lines or areas, 0..8191),
Detect.FaceDetection, Detect.CarShapeDetection, a channel each; the state
is shared by every connection. Other configuration names stay unanswered.
  --detect KIND       xm (all of them, the default), motion (MotionDetect
                      only; the others answer Ret 607), none (607 for each)
  --detect-log FILE   append each ConfigSet as a JSON line: time, peer, name,
                      the value
  --detect-stubborn   answer ConfigSet Ret 100 and keep the old values (a
                      camera that says OK and changes nothing)

The camera's own settings (vigil's camset_netip.c), over ConfigGet 1042 /
ConfigSet 1040 and Ability 1360, a channel each, shared by every
connection: AVEnc.VideoColor (two time sections, Brightness, Contrast,
Saturation, Hue 0..100, Acutance), Camera.Param (DayNightColor,
PictureMirror, PictureFlip as hex strings), Camera.ParamEx (BroadTrends:
AutoGain, Gain), Simplify.Encode (main 1080P H.264 25 fps 4096 kbit/s VBR
GOP 2 Quality 4, sub D1 H.264 15 fps 512 CBR), AVEnc.VideoWidget
(ChannelTitle Name, the title's and the time's EncodeBlend, PreviewBlend,
RelativePos) and EncodeCapability (main D1, 720P, 1080P; sub D1, CIF;
H.264 and H.265). A ConfigSet of an encoding the capability does not list
(a resolution, a codec, FPS above 25) is answered Ret 606 and not kept.
  --camset KIND        xm (all of them, the default), encode (Simplify.Encode
                       and EncodeCapability only, as a camera with few
                       configurations; the others Ret 607), none (607 each)
  --camset-log FILE    append each of their ConfigSets as a JSON line: time,
                       peer, name, the value
  --camset-stubborn    answer their ConfigSets Ret 100 and keep the old values
  --camset-refuse NAME answer ConfigSet of NAME Ret 605 (feature not supported)
  --camset-delay MS    take so long over each configuration question, as a
                       real one does (150 ms)
  --camset-dual        a camera with an infrared and a white light (the
                       day/night modes 3 smart, 4 white, 5 infrared only)
  --update KIND        what 2016 (a newer firmware?) answers: none (Ret 109),
                       newer, no (Ret 607), silent (nothing)
  --clip-h265 FILE     the main stream's video while Simplify.Encode says H.265
                       (a 640x360 clip)
  --clip-d1 FILE       ... while it says D1 in H.264 (a 704x576 clip)
The video follows a change at its next loop through the clip, as a
camera's encoder restarts: its I-frame headers say the new codec and size.

AI pushes (XM's OPIntelAnalysePushImg, OpenIPC/majestic#375): a client's
subscription (2060, {"OPIntelAnalysePushImg": {"Channel", "IntelType",
"Opr", "ImgTypeMsk"}}) is answered 2061 Ret 100 for the IntelTypes of
--ai ("CarPlate,HumanDetection", "all"; others Ret 607), and the client is
then pushed a record per picture: a 32-byte header (u32 JPEG length, 0,
u32 JSON length + 1, 0, 16 reserved bytes), the JPEG, 16 bytes of padding,
the JSON with its NUL. The msgid is --ai-msgid (the real one is not known
yet); --ai-split N splits a record over messages of N bytes.
  --ai-two          an ImgTypeMsk above 3 (a plate's own picture) refused
  --ai-stock        as XM's own firmwares (measured on an NT98566 camera):
                    each login its own session; a 2060 on a connection that
                    streams is never answered; a connection that sends 2062
                    {"OPIntelAnalysePushImg": {"Opr": "Claim"}} with a
                    session in its header (no login of its own) is answered
                    2063 Ret 100, an empty 2066, and gets that session's
                    pushes, the target picture only unless order= says
                    otherwise; the records keep whatever was in the buffer at
                    0x0C..0x1F, no padding, the JSON ending "\n\0". Use
                    with --ai-msgid 3016 (the real one).
  --ai-stock-drop S the first claimed session's logged-in connection closed
                    by the camera S seconds after its claim, once (the
                    NT98566 IPCs did now and then)
  --ai-stock-beat S an empty 2066 on the claimed connection every S seconds
                    (the real ones: 30), as well as the first
  --ai-stock-mute WHICH:S  S seconds after a claim one connection goes silent
                    but stays open: "claim" sends nothing more, "ctl" (the
                    subscriptions') does not answer any more
  --alive S         the login's AliveInterval (20)
  --ai-stock-slow S each login after the first answered S seconds late
  --ai-ctl PORT     UDP on 127.0.0.1: each datagram a detection pushed to the
                    clients that asked for its kind, "KIND [key=value ...]":
                      plate text=A123BC [color=0] [conf=95] [obj=ID]
                            [schema=old|new|both] [order=full,target] [said=1]
                      human [obj=ID] [order=target,full]
                      face, odd (a FaceDetectType nobody knows)
                    order: which pictures and in what order (full, target,
                    and of a plate "plate", its own picture, ImgType 3);
                    said=1 puts ImgType 1/2 in each push's JSON.
                    tests/data/ai_*.jpg are the pictures.

Fault modes for tests:
  --chatty          never answer the login; send unrelated messages instead
  --stall           after Start, send one media header and part of its body,
                    then nothing
  --video-frames N  after N video frames, send only audio (0x1FA) chunks
  --no-title        never answer ChannelTitle (firmwares that do not know it)
"""
import argparse
import hashlib
import os
import json
import os
import socket
import struct
import sys
import threading
import time

HDR = struct.Struct("<BB2xII2xHI")
SNAPSHOT = [b""]
CLOCK_SKEW = 0                  # s the camera's clock is off (--clock-skew)
CHUNK = 8192


def sofia(password):
    d = hashlib.md5(password.encode()).digest()
    chars = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    return "".join(chars[(d[2 * i] + d[2 * i + 1]) % 62] for i in range(8))


def nal_units(data):
    """Split Annex-B into NAL units (without start codes)."""
    i, n, starts = 0, len(data), []
    while i + 3 <= n:
        if data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 1:
            starts.append(i + 3)
            i += 3
        else:
            i += 1
    out = []
    for k, s in enumerate(starts):
        e = starts[k + 1] - 3 if k + 1 < len(starts) else n
        while e > s and data[e - 1] == 0:
            e -= 1
        out.append(data[s:e])
    return out


def access_units(data, h265):
    """Group NAL units into frames: non-VCL units go with the next picture."""
    aus, cur = [], []
    for nal in nal_units(data):
        t = (nal[0] >> 1) & 0x3F if h265 else nal[0] & 0x1F
        vcl = t < 32 if h265 else 1 <= t <= 5
        key = (16 <= t <= 21) if h265 else t == 5
        cur.append(nal)
        if vcl:
            aus.append((key, b"".join(b"\x00\x00\x00\x01" + x for x in cur)))
            cur = []
    return aus


sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_audio import load as load_audio  # noqa: E402
from fake_audio import Speaker  # noqa: E402

SPEAKER = [None]                # the one Speaker
TALKER = [None]                 # the Client that has it
TALK_LOCK = threading.Lock()

AUDIO_CODES = {"pcma": 14, "pcmu": 10, "aac": 26, "opus": 0x30}
RATE_CODES = {8000: 2, 11025: 3, 16000: 4, 22050: 6, 32000: 7, 44100: 8, 48000: 9}


def adts(asc, au):
    """A raw AAC access unit back into an ADTS frame."""
    aot, fi, ch = asc[0] >> 3, (asc[0] & 7) << 1 | asc[1] >> 7, (asc[1] >> 3) & 15
    n = len(au) + 7
    return bytes([0xFF, 0xF1, (aot - 1) << 6 | fi << 2 | ch >> 2, (ch & 3) << 6 | n >> 11,
                  (n >> 3) & 0xFF, (n & 7) << 5 | 0x1F, 0xFC]) + au


class Audio:
    """The audio frames due by now, one 0x1FA frame each."""
    def __init__(self, args):
        here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data")
        self.frames, self.samples, self.rate, _, self.asc = load_audio(
            args.audio, args.audio_rate, os.path.join(here, "tone_16k.aac"), os.path.join(here, "tone_48k.opus"))
        self.code = args.audio_code if args.audio_code >= 0 else AUDIO_CODES[args.audio]
        self.rate_code = RATE_CODES.get(self.rate, 2)
        self.aac = args.audio == "aac"
        self.t0, self.done, self.i = None, 0, 0

    def due(self):
        now = time.monotonic()
        if self.t0 is None:
            self.t0 = now
        out = []
        while self.t0 + self.done / self.rate <= now:
            k = self.i % len(self.frames)
            body = adts(self.asc, self.frames[k]) if self.aac else self.frames[k]
            out.append(struct.pack(">I", 0x1FA) + struct.pack("<BBH", self.code, self.rate_code, len(body)) + body)
            self.done += self.samples[k]
            self.i += 1
        return out


class Head:
    """A PTZ head: where it points, what moves it, its presets."""
    DIRS = {"DirectionUp": (0, 1), "DirectionDown": (0, -1), "DirectionLeft": (-1, 0),
            "DirectionRight": (1, 0), "DirectionLeftUp": (-1, 1), "DirectionLeftDown": (-1, -1),
            "DirectionRightUp": (1, 1), "DirectionRightDown": (1, -1)}

    def __init__(self, log):
        self.lock = threading.Lock()
        self.pan, self.tilt, self.zoom = 0.0, 0.0, 1.0
        self.moving, self.step, self.since = None, 0, 0.0
        self.presets = {}
        self.log = log

    def _settle(self, now):
        if self.moving:
            dt = now - self.since
            if self.moving in self.DIRS:
                dx, dy = self.DIRS[self.moving]
                self.pan = max(-180.0, min(180.0, self.pan + dx * 4.0 * self.step * dt))
                self.tilt = max(-90.0, min(90.0, self.tilt + dy * 4.0 * self.step * dt))
            elif self.moving in ("ZoomTile", "ZoomWide"):
                self.zoom = max(1.0, min(30.0, self.zoom + (0.5 if self.moving == "ZoomTile" else -0.5) * dt))
        self.since = now

    def command(self, peer, req):
        op = req.get("OPPTZControl", {})
        cmd, par = op.get("Command"), op.get("Parameter", {})
        preset, step, tour = par.get("Preset"), par.get("Step"), par.get("Tour")
        now = time.time()
        with self.lock:
            self._settle(now)
            if cmd in self.DIRS or cmd in ("ZoomTile", "ZoomWide", "FocusNear", "FocusFar", "IrisLarge",
                                           "IrisSmall"):
                if preset == -1:
                    if self.moving == cmd:
                        self.moving = None
                else:
                    self.moving, self.step = cmd, step if isinstance(step, int) and 1 <= step <= 8 else 1
            elif cmd == "SetPreset":
                self.presets[preset] = (self.pan, self.tilt, self.zoom)
            elif cmd == "GotoPreset" and preset in self.presets:
                self.moving = None
                self.pan, self.tilt, self.zoom = self.presets[preset]
            elif cmd == "ClearPreset":
                self.presets.pop(preset, None)
            line = {"t": round(now, 3), "peer": peer, "cmd": cmd, "channel": par.get("Channel"), "preset": preset,
                    "step": step, "tour": tour, "pan": round(self.pan, 1), "tilt": round(self.tilt, 1),
                    "zoom": round(self.zoom, 2), "moving": self.moving}
        if self.log:
            with open(self.log, "a") as f:
                f.write(json.dumps(line) + "\n")
        print("netip_server: ptz %s" % json.dumps(line), flush=True)
def xm_rule(enable=False, rtype=0):
    return {"Enable": enable, "RuleType": rtype,
            "RuleLine": {"AlarmDirect": 0, "Pts": {"StartX": 0, "StartY": 0, "StopX": 0, "StopY": 0}},
            "RuleRegion": {"AlarmDirect": 0, "PtsNum": 0, "Pts": [{"X": 0, "Y": 0} for _ in range(4)]}}


class Detect:
    """XM's Detect configuration of a one-channel camera."""

    def __init__(self, kind, log, stubborn):
        self.lock = threading.Lock()
        self.kind, self.log, self.stubborn = kind, log, stubborn
        handler = {"AlarmOutEnable": False, "RecordEnable": True, "RecordLatch": 30, "SnapEnable": False,
                   "MessageEnable": True, "TipEnable": True, "VoiceEnable": False, "VoiceType": 520,
                   "VoiceTipInterval": 0, "TimeSection": [["1 00:00:00-24:00:00"] + ["0 00:00:00-24:00:00"] * 5] * 7}
        line = xm_rule(True, 0)
        line["RuleLine"] = {"AlarmDirect": 0, "Pts": {"StartX": 1024, "StartY": 6144, "StopX": 7168, "StopY": 6144}}
        self.cfg = {
            "Detect.MotionDetect": [{"Enable": True, "Level": 3, "Region": ["0x003FFFFF"] * 18,
                                     "EventHandler": handler}],
            "Detect.HumanDetection": [{"Enable": True, "Sensitivity": 2, "ShowRule": 1, "ShowTrack": 0,
                                       "ObjectType": 0, "PedRule": [line, xm_rule(), xm_rule(), xm_rule()]}],
            "Detect.FaceDetection": [{"Enable": False, "Sensitivity": 2}],
            "Detect.CarShapeDetection": [{"Enable": False}],
        }
        self.sysfn = {"AlarmFunction": {"MotionDetect": True, "BlindDetect": True, "LossDetect": True,
                                        "HumanDection": True, "PEAInHumanPed": True, "NetAlarm": True}}

    def has(self, name):
        if self.kind == "none":
            return False
        return name == "Detect.MotionDetect" or self.kind in ("xm", "denied")

    def get(self, name):
        with self.lock:
            if name == "SystemFunction":
                fn = json.loads(json.dumps(self.sysfn))
                if self.kind == "denied":
                    return 100, {"AlarmFunction": {k: False for k in ("MotionDetect", "HumanDection", "FaceDetect",
                                                                      "CarShapeDetection")}}
                if self.kind != "xm":
                    fn["AlarmFunction"].pop("HumanDection")
                    fn["AlarmFunction"].pop("PEAInHumanPed")
                return 100, fn
            if name in self.cfg and self.has(name):
                return 100, json.loads(json.dumps(self.cfg[name]))
            return 607, None

    def set(self, peer, name, value):
        with self.lock:
            if name not in self.cfg or not self.has(name) or not isinstance(value, list):
                return 607
            if self.log:
                with open(self.log, "a") as f:
                    f.write(json.dumps({"t": round(time.time(), 3), "peer": peer, "name": name, "value": value}) + "\n")
            print("netip_server: ConfigSet %s" % name, flush=True)
            if not self.stubborn:
                self.cfg[name] = value
            return 100


class CamSet:
    """A one-channel XM camera's image, encoding and OSD configuration."""
    NAMES = ("AVEnc.VideoColor", "Camera.Param", "Camera.ParamEx", "Simplify.Encode", "AVEnc.VideoWidget",
             "Camera.WhiteLight", "Camera.ClearFog", "AVEnc.SmartH264V2", "General.Location", "Camera.SpecialNight",
             "fVideo.Volume", "AVEnc.ROI")
    MAIN_RES, SUB_RES = ("D1", "720P", "1080P"), ("D1", "CIF")
    # 1920x1080 at 25 and 720x576 at 15, pixels a second
    POWER = 1920 * 1080 * 25 + 720 * 576 * 15

    def __init__(self, args):
        self.lock = threading.Lock()
        self.kind, self.log, self.stubborn = args.camset, args.camset_log, args.camset_stubborn
        self.refuse = args.camset_refuse
        self.dual = args.camset_dual            # both lights: the day/night mode says which
        color = {"Acutance": 3848, "Brightness": 50, "Contrast": 50, "Gain": 0, "Hue": 50, "Saturation": 50,
                 "Whitebalance": 128}
        title = args.title or "CAM1"
        self.cfg = {
            "AVEnc.VideoColor": [[{"Enable": True, "TimeSection": "0 00:00:00-24:00:00", "VideoColorParam": color},
                                  {"Enable": False, "TimeSection": "0 00:00:00-24:00:00",
                                   "VideoColorParam": dict(color)}]],
            "Camera.Param": [{"AeSensitivity": 5, "ApertureMode": "0x00000000", "BLCMode": "0x00000000",
                              "DayNightColor": "0x00000003" if self.dual else "0x00000000", "Day_nfLevel": 3,
                              "DncThr": 30, "ElecLevel": 50, "EsShutter": "0x00000002",
                              "ExposureParam": {"LeastTime": "0x00000064", "Level": 0, "MostTime": "0x00010000"},
                              "GainParam": {"AutoGain": 1, "Gain": 50}, "IRCUTMode": 0, "IrcutSwap": 0,
                              "Night_nfLevel": 5, "PictureFlip": "0x00000000", "PictureMirror": "0x00000000",
                              "RejectFlicker": "0x00000000", "WhiteBalance": "0x00000000"}],
            "Camera.ParamEx": [{"AeMeansure": 0, "AutomaticAdjustment": 3, "BroadTrends": {"AutoGain": 0, "Gain": 50},
                                "CorridorMode": 0, "Dis": 0, "ExposureTime": "0x00000100", "Ldc": 0,
                                "LightRestrainLevel": 0, "LowLuxMode": 1, "PreventOverExpo": 0, "Style": "type1"}],
            "Camera.WhiteLight": {"Brightness": 50, "MoveTrigLight": {"Duration": 60, "Level": 3},
                                  "WorkMode": "Intelligent" if self.dual else "Auto",
                                  "WorkPeriod": {"EHour": 6, "EMinute": 0, "Enable": 1, "SHour": 18, "SMinute": 0}},
            "Camera.ClearFog": [{"enable": False, "level": 50}],
            "AVEnc.SmartH264V2": [{"Smart264V2": [{"SmartH264": False}, {"SmartH264": False}],
                                   "Smart264PlusV2": [{"SmartH264Plus": 0}, {"SmartH264Plus": 0}]}],
            "General.Location": {"VideoFormat": "PAL"},
            "Simplify.Encode": [{"MainFormat": {"AudioEnable": False, "VideoEnable": True, "Video": {
                                     "BitRate": 4096, "BitRateControl": "VBR", "Compression": "H.264", "FPS": 25,
                                     "GOP": 2, "Quality": 4, "Resolution": "1080P"}},
                                 "ExtraFormat": {"AudioEnable": False, "VideoEnable": True, "Video": {
                                     "BitRate": 512, "BitRateControl": "CBR", "Compression": "H.264", "FPS": 15,
                                     "GOP": 2, "Quality": 3, "Resolution": "D1"}}}],
            "AVEnc.VideoWidget": [{"ChannelTitle": {"Name": title, "SerialNo": "H264DVR00001"},
                                   "ChannelTitleAttribute": {"BackColor": "0x80000000", "EncodeBlend": True,
                                                             "FrontColor": "0x00FFFFFF", "PreviewBlend": True,
                                                             "RelativePos": [6144, 7680, 0, 0]},
                                   # listed eight, drawn four (BlindCapability)
                                   "Covers": [{"BackColor": "0x80000000", "EncodeBlend": False,
                                               "FrontColor": "0xF0FFFFFF", "PreviewBlend": False,
                                               "RelativePos": [1024, 1024, 2048, 2048]} for _ in range(8)],
                                   "CoversNum": 0,
                                   "TimeTitleAttribute": {"BackColor": "0x80000000", "EncodeBlend": True,
                                                          "FrontColor": "0x00FFFFFF", "PreviewBlend": True,
                                                          "RelativePos": [128, 128, 0, 0]}}],
        }
        if self.dual:
            self.cfg["Camera.ParamEx"][0]["DayNightSwitch"] = {"KeepDayPeriod": "0 07:00:00-24:00:00", "SwitchMode": 0}
            self.cfg["Camera.SpecialNight"] = {"enable": False}
            self.cfg["AVEnc.ROI"] = [{"ROINum": 0, "ROIList": [{"Enable": False, "Level": 0, "X": 0, "Y": 0, "Width": 0,
                                                                "Height": 0} for _ in range(4)]}]
            self.cfg["fVideo.Volume"] = [{"AudioMode": "Single", "LeftVolume": 60, "RightVolume": 60}]
        self.first = json.dumps(self.cfg)       # its maker's
        self.cap = {"EncodeInfo": [{"CompressionMask": "0x00000180", "Enable": True, "HaveAudio": True,
                                    "ResolutionMask": "0x00004801", "StreamType": "MainStream"},
                                   {"CompressionMask": "0x00000180", "Enable": True, "HaveAudio": True,
                                    "ResolutionMask": "0x00000009", "StreamType": "ExtraStream"}],
                    "ImageSizePerChannel": ["0x00004801"], "ExImageSizePerChannel": ["0x00000009"],
                    "MaxEncodePower": 0, "ChannelMaxSetSync": 0}
        if self.kind == "xm":
            # the sub-stream's sizes under each main one (by its bit): CIF alone under D1
            under = ["0x00000000"] * 19
            under[0], under[11], under[14] = "0x00000008", "0x00000009", "0x00000009"
            self.cap.update({"MaxEncodePowerPerChannel": ["0x%08X" % self.POWER], "ExImageSizePerChannelEx": [under]})

    def has(self, name):
        if self.kind == "none":
            return False
        return self.kind == "xm" or name in ("Simplify.Encode", "EncodeCapability")

    def get(self, name):
        with self.lock:
            if name == "EncodeCapability" and self.has(name):
                return 100, json.loads(json.dumps(self.cap))
            if name == "Camera" and self.has(name):
                return 100, {"Count": 8, "ElecLevel": 50, "Speeds": [
                    "0x00004E20", "0x0000208D", "0x00000FA0", "0x000007D0", "0x000003E8", "0x000001F4", "0x000000FA",
                    "0x00000064"], "SupportIntellDoubleLight": 1 if self.dual else 0, "SupportPreventOverExpo": 1,
                    "SupManualSwitchDayNight": 1 if self.dual else 0}
            if name in self.cfg and self.has(name):
                return 100, json.loads(json.dumps(self.cfg[name]))
            return 607, None

    def bad_encode(self, value):
        """Why an encoding cannot be taken, or None."""
        for fmt, names in (("MainFormat", self.MAIN_RES), ("ExtraFormat", self.SUB_RES)):
            v = ((value[0] if value else {}).get(fmt) or {}).get("Video") or {}
            if v.get("Resolution") not in names or v.get("Compression") not in ("H.264", "H.265") or \
                    not 1 <= int(v.get("FPS", 0)) <= 25:
                return fmt
        if self.kind == "xm" and not value[0]["MainFormat"]["VideoEnable"]:
            return "MainFormat"
        return None

    def set(self, peer, name, value):
        with self.lock:
            if name not in self.cfg or not self.has(name) or not isinstance(value, type(self.cfg[name])):
                return 607
            if self.log:
                with open(self.log, "a") as f:
                    f.write(json.dumps({"t": round(time.time(), 3), "peer": peer, "name": name, "value": value}) + "\n")
            print("netip_server: ConfigSet %s" % name, flush=True)
            if name == self.refuse:
                return 605
            if name == "Simplify.Encode" and self.bad_encode(value):
                return 606
            if not self.stubborn:
                self.cfg[name] = value
            return 100

    def defaults(self):
        with self.lock:
            self.cfg = json.loads(self.first)

    def main_video(self):
        with self.lock:
            v = self.cfg["Simplify.Encode"][0]["MainFormat"]["Video"]
            return v.get("Compression"), v.get("Resolution")


class Maint:
    """What a camera says of itself, its log (300 lines, as many a page as
    XM's), updates and the reboot."""
    PAGE = 128

    def __init__(self, args):
        self.args = args
        day = time.localtime()
        # today's, whenever the test runs
        t0 = max(time.time() - 3600, time.mktime(day[:3] + (0, 0, 0, 0, 0, -1)))
        kinds = (("LogIn", "admin", "admin,DVRIP-Web:192.0.2.7"), ("LogOut", "admin", "admin,DVRIP-Web:192.0.2.7"),
                 ("CloudStatus", "System", "DSS:up"), ("Message", "System", ": \u043a\u0430\u043c\u0435\u0440\u0430\nok"))
        self.lines = [dict(zip(("Type", "User", "Data"), kinds[i % 4]), Position=i,
                           Time=time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(t0 - 86400 * 3 if i < 40 else t0 + i)))
                      for i in range(300)]

    def info(self):
        return {"AudioInChannel": 1, "BuildTime": "2026-05-25 14:45:45", "DeviceModel": "IPC_TEST_G6S",
                "DeviceRunTime": "0x00002672", "HardWare": "TEST_HW", "SerialNo": "0123456789abcdef",
                "SoftWareVersion": "V1.00.T01", "VideoInChannel": 1}

    def log(self, q):
        pos = int(q.get("LogPosition", 0))
        if pos:
            return [x for x in self.lines if x["Position"] >= pos][:self.PAGE]
        return [x for x in self.lines if q.get("BeginTime", "") <= x["Time"] <= q.get("EndTime", "")][:self.PAGE]

    def version(self):
        how = self.args.update
        if how == "newer":
            return {"Ret": 100, "OPVersionRep": {"FileVer": "V1.00.T02", "Date": "2026-12-01", "FileSize": 8388608,
                                                 "FileName": "General_TEST.bin", "ChangeLog": "Night picture\r\nTime"}}
        return {"Ret": 109 if how == "none" else 607}


CAMSET = [None]
MAINT = [None]
CLIPS = {}                      # "h265", "d1": (aus, h265, width, height)
DETECT = [None]
CLIENTS = set()
CLIENTS_LOCK = threading.Lock()
DROPPED = [False, False]             # --drop-after done; --ai-stock-drop done


def alarm_body(session, event, status, channel):
    info = {"Channel": channel, "Event": event,
            "StartTime": time.strftime("%Y-%m-%d %H:%M:%S")}
    if status != "-":
        info["Status"] = status
    return {"AlarmInfo": info, "Name": "AlarmInfo", "SessionID": "0x%08X" % session}


AI_KINDS = {"plate": "CarPlate", "human": "HumanDetection", "face": "Face", "odd": "HumanDetection"}
AI_PICS = {}


def ai_pics():
    if not AI_PICS:
        d = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data")
        for k, f in (("car", "ai_car_640x360.jpg"), ("plate", "ai_plate_200x60.jpg"), ("own", "ai_plate_128x64.jpg"),
                     ("person", "ai_person_640x360.jpg"), ("person_t", "ai_person_90x200.jpg")):
            AI_PICS[k] = open(os.path.join(d, f), "rb").read()
    return AI_PICS


def ai_json(kind, opts, pic):
    """The JSON of one push: XM's old or new schema for a plate, or both."""
    now = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(time.time() + CLOCK_SKEW))
    o = {"EnterOrLeave": 0, "PictureType": "jpg", "Time": now, "TCPTime": time.strftime("%Y%m%d%H%M%S")}
    if kind == "plate":
        text = opts.get("text", "A123BC")
        o.update({"FaceDetectType": "VehicleDetection", "VehicleID": opts.get("obj", "track-0001")})
        schema = opts.get("schema", "both")
        if schema in ("old", "both"):
            o.update({"CarPlate": text, "CarPlateColor": int(opts.get("color", 0)),
                      "CarPlateAccuracy": float(opts.get("conf", 95)), "CarPlateX": 270, "CarPlateY": 255,
                      "CarPlateWidth": 100, "CarPlateHeight": 30})
        if schema in ("new", "both"):
            o.update({"PlateCode": text, "PlateType": 1,
                      "PlateRect": {"TopY": 255, "LeftX": 270, "Width": 100, "Height": 30}})
    elif kind == "human":
        o.update({"FaceDetectType": "HumanDetection", "ObjectID": opts.get("obj", "person-1"),
                  "Rect": {"LeftX": 285, "TopY": 110, "Width": 70, "Height": 190}})
    elif kind == "face" and opts.get("stock") == "1":
        # as a stock XM IPC says it (NT98566, V5.00.R02): FaceID, the box in 0..8191
        fid = int(opts.get("obj", "553"))
        o = {"AlgorithmVersion": 0, "Clearness": 89, "EnterOrLeave": 0, "FaceDetectType": "FaceDetection",
             "FaceID": fid, "FaceSN": fid, "PictureType": "jpg", "Time": now,
             "OriginalCoordinates": {"bottom": 6143, "left": 2730, "right": 6143, "top": 2730}}
    elif kind == "face":
        o.update({"FaceDetectType": "FaceDetection", "ObjectID": opts.get("obj", "face-1")})
    else:
        o.update({"FaceDetectType": "SmokeDetection", "ObjectID": opts.get("obj", "odd-1")})
    if opts.get("said") == "1":
        o["ImgType"] = {"full": 1, "target": 2, "plate": 3}[pic]
    return {"Name": "OPIntelAnalysePushImg", "OPIntelAnalysePushImg": o}


def ai_record(jpeg, doc, stock=False):
    if stock:
        js = json.dumps(doc).encode() + b"\n\x00"
        return struct.pack("<III", len(jpeg), 0, len(js)) + bytes(range(0xD7, 0xD7 - 20, -1)) + jpeg + js
    js = json.dumps(doc).encode() + b"\x00"
    return struct.pack("<IIII16x", len(jpeg), 0, len(js), 0) + jpeg + b"\x00" * 16 + js


SESSIONS = {}                           # --ai-stock: session -> its logged-in Client
SESSIONS_LOCK = threading.Lock()
NEXT_SESSION = [0x8C]


class Client(threading.Thread):
    def __init__(self, sock, args, aus, h265, head=None, sub=None):
        super().__init__(daemon=True)
        self.s, self.args, self.aus, self.h265, self.head = sock, args, aus, h265, head
        self.sub = sub                  # (aus, h265) of --sub-file
        self.base = (aus, h265, args.width, args.height)
        self.sub_claimed = False
        self.fps = args.fps
        self.session, self.streaming = 0x1234ABCD, False
        self.force_key = False          # 1562: the next frame is a keyframe
        self.alarms = False
        self.ai = set()                 # IntelTypes subscribed to
        self.mute_at = 0                # --ai-stock-mute: silent from then on
        self.claimer = None             # --ai-stock: the connection that claimed this session's pushes
        if args.ai_stock:
            with SESSIONS_LOCK:
                self.session = NEXT_SESSION[0]
                NEXT_SESSION[0] += 1
        self.lock = threading.Lock()

    def alarm(self, event, status, channel=0):
        if not self.alarms:
            return
        try:
            self.send(1504, alarm_body(self.session, event, status, channel))
            print("netip_server: alarm %s %s ch%d sent" % (event, status, channel), flush=True)
        except OSError:
            pass

    def ai_push(self, kind, opts):
        """One detection's pictures, as --ai-ctl asked."""
        if AI_KINDS.get(kind) not in self.ai:
            return
        pics = ai_pics()
        full, target = (pics["car"], pics["plate"]) if kind == "plate" else (pics["person"], pics["person_t"])
        msgid, split, stock = self.args.ai_msgid, self.args.ai_split, self.args.ai_stock
        to = self.claimer if stock else self
        if to is None:
            return                      # stock: nobody claimed them
        try:
            for pic in opts.get("order", "target" if stock else "full,target").split(","):
                if stock:
                    opts = dict(opts, stock="1")
                rec = ai_record({"full": full, "target": target, "plate": pics["own"]}[pic], ai_json(kind, opts, pic), stock)
                parts = [rec[i:i + split] for i in range(0, len(rec), split)] if split else [rec]
                with to.lock:
                    for part in parts:
                        to.s.sendall(HDR.pack(0xFF, 1, self.session, 0, msgid, len(part)) + part)
                print("netip_server: AI push %s %s (%d bytes, %d messages)" % (kind, pic, len(rec), len(parts)),
                      flush=True)
        except OSError:
            pass

    def alarm_script(self):
        t0 = time.monotonic()
        for step in self.args.alarm_script.split(","):
            parts = step.strip().split(":")
            if len(parts) < 3:
                continue
            at, event, status = float(parts[0]), parts[1], parts[2]
            channel = int(parts[3]) if len(parts) > 3 else 0
            time.sleep(max(0.0, t0 + at - time.monotonic()))
            if not self.alarms:
                return
            self.alarm(event, status, channel)

    def beat(self):
        try:
            while True:
                time.sleep(self.args.ai_stock_beat)
                if self.mute_at and time.time() >= self.mute_at:
                    print("netip_server: the claimed connection goes silent", flush=True)
                    return
                self.send(2066, b"", raw=True)
        except OSError:
            pass

    def drop_after_claim(self):
        time.sleep(self.args.ai_stock_drop)
        print("netip_server: AI push session 0x%08X closed by the camera" % self.session, flush=True)
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def drop_later(self):
        time.sleep(self.args.drop_after)
        print("netip_server: dropping the connection", flush=True)
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def send(self, msgid, body, raw=False):
        if not raw:
            body = json.dumps(body).encode() + b"\x0a\x00"
        with self.lock:
            self.s.sendall(HDR.pack(0xFF, 1, self.session, 0, msgid, len(body)) + body)

    def recv_exact(self, n):
        buf = b""
        while len(buf) < n:
            part = self.s.recv(n - len(buf))
            if not part:
                raise ConnectionError
            buf += part
        return buf

    def snapshot(self, req):
        ch = (req.get("OPSNAP") or {}).get("Channel", 0)
        mode = self.args.snap_mode
        print("netip_server: snapshot of channel %s (%s)" % (ch, mode), flush=True)
        if mode == "silent":
            return
        if mode == "refuse":
            self.send(1561, {"Name": "OPSNAP", "Ret": 103, "SessionID": "0x%08X" % self.session})
            return
        jpeg = SNAPSHOT[0]
        if mode == "one":
            self.send(1561, jpeg, raw=True)
            return
        if mode == "framed":
            w, h = self.args.width // 8, self.args.height // 8
            jpeg = struct.pack(">I", 0x1FE) + struct.pack("<BBBBII", 0, 1, w & 255, h & 255, 0, len(jpeg)) + jpeg
        parts = [jpeg[i:i + CHUNK] for i in range(0, len(jpeg), CHUNK)]
        with self.lock:
            for i, part in enumerate(parts):
                total = len(parts) if mode == "split" else 0
                hdr = struct.pack("<BB2xIIBBHI", 0xFF, 1, self.session, 0, total, i if total else 0, 1561, len(part))
                self.s.sendall(hdr + part)

    def clip(self):
        """What the main stream shows as the camera is set: (aus, h265, width, height)."""
        if self.sub_claimed or not CAMSET[0] or not CLIPS:
            return self.aus, self.h265, self.args.width, self.args.height
        comp, res = CAMSET[0].main_video()
        if comp == "H.265" and "h265" in CLIPS:
            return CLIPS["h265"]
        if comp == "H.264" and res == "D1" and "d1" in CLIPS:
            return CLIPS["d1"]
        return self.base

    def stream(self):
        fps = self.fps
        aus, h265, width, height = self.clip()
        w, h = width // 8, height // 8
        codec = (3 if h265 else 2) | (w >> 8 & 3) << 4 | (h >> 8 & 3) << 6
        if self.args.stall or (self.args.sub_stall and self.sub_claimed):
            with self.lock:
                self.s.sendall(HDR.pack(0xFF, 1, self.session, 0, 1412, 1000) + b"\0" * 10)
            print("netip_server: part of a body sent, then nothing", flush=True)
            while self.streaming:
                time.sleep(0.5)
            return
        t_next = time.monotonic()
        sent = 0
        # frames since the last I-frame sent; joined mid-GOP, one was just before
        since_key = 0 if self.args.mid_gop else None
        skip = len(aus) * 3 // 5 if self.args.mid_gop else 0
        audio = Audio(self.args) if self.args.audio else None
        while self.streaming:
            now = self.clip()
            if now[0] is not aus:
                aus, h265, width, height = now
                w, h = width // 8, height // 8
                codec = (3 if h265 else 2) | (w >> 8 & 3) << 4 | (h >> 8 & 3) << 6
                print("netip_server: the encoder restarts: %s %dx%d" % ("H.265" if h265 else "H.264", width,
                                                                        height), flush=True)
            for key, au in aus:
                if not self.streaming:
                    return
                if skip:
                    skip -= 1
                    continue
                if self.force_key and not key:
                    continue            # on to the next keyframe, at once
                if key and self.force_key:
                    self.force_key = False
                    print("netip_server: keyframe sent as asked", flush=True)
                elif key and self.args.gop and since_key is not None and since_key < self.args.gop:
                    since_key += 1
                    continue            # a long GOP: this keyframe is not one
                if key:
                    since_key = 0
                elif since_key is not None:
                    since_key += 1
                for frame in audio.due() if audio else ():
                    self.send(1412, frame, raw=True)
                if self.args.video_frames and sent >= self.args.video_frames:
                    audio = struct.pack(">I", 0x1FA) + struct.pack("<BBH", 0xE, 2, 320) + b"\xd5" * 320
                    self.send(1412, audio, raw=True)
                    time.sleep(0.04)
                    continue
                sent += 1
                if key:
                    head = struct.pack(">I", 0x1FC) + struct.pack("<BBBBII", codec, fps, w & 255, h & 255, 0, len(au))
                else:
                    head = struct.pack(">I", 0x1FD) + struct.pack("<I", len(au))
                payload = head + au
                for off in range(0, len(payload), CHUNK):
                    self.send(1412, payload[off:off + CHUNK], raw=True)
                t_next += 1.0 / fps
                time.sleep(max(0.0, t_next - time.monotonic()))

    def talk(self, msgid, req, body):
        """OPTalk (1434, 1430) and its audio (1432); 1 when handled."""
        sid = "0x%08X" % self.session
        if msgid == 1432:
            if TALKER[0] is self and len(body) >= 8 and body[:4] == b"\x00\x00\x01\xfa":
                n = struct.unpack("<H", body[6:8])[0]
                SPEAKER[0].audio(body[4], body[8:8 + n])
            return 1
        if msgid not in (1430, 1434):
            return 0
        action = (req.get("OPTalk") or {}).get("Action", "")
        if self.args.no_talk:
            self.send(msgid + 1, {"Name": "OPTalk", "Ret": 607, "SessionID": sid})
            return 1
        with TALK_LOCK:
            if action in ("Claim", "Start"):
                if TALKER[0] not in (None, self):
                    ret = 503
                else:
                    ret = 100
                    if TALKER[0] is None:
                        TALKER[0] = self
                        SPEAKER[0].start("%s:%d" % self.s.getpeername(), action)
            elif action == "Stop":
                ret = 100 if TALKER[0] is self else 504
                if TALKER[0] is self:
                    TALKER[0] = None
                    SPEAKER[0].stop()
            else:
                ret = 103
        print("netip_server: OPTalk %s -> %d" % (action, ret), flush=True)
        self.send(msgid + 1, {"Name": "OPTalk", "Ret": ret, "SessionID": sid})
        return 1

    def ability(self, req):
        name = req.get("Name", "")
        sid = "0x%08X" % self.session
        if name == "SystemFunction":
            _, fn = DETECT[0].get(name)                 # the detection's abilities, and talk's
            fn.setdefault("PreviewFunction", {}).update({"Talk": not self.args.no_talk, "Tour": True})
            if CAMSET[0].kind == "xm":
                fn.setdefault("OtherFunction", {}).update({"SupportCameraWhiteLight": True, "SupportCamareStyle": True,
                                                           "SupportCorridorMode": False, "SupportLowLuxMode": True})
                if CAMSET[0].dual:
                    fn.setdefault("EncodeFunction", {})["SupportROI"] = True
                    fn["OtherFunction"].update({"SupportHideNormalDLMode": True, "SupportSoftPhotosensitive": True, "SupportPlateDetect": True,
                                                "SupportCorridorMode": True, "SpecialNight": True, "SupportSetVolume": True})
                fn.setdefault("EncodeFunction", {}).update({"SmartH264": True, "SmartH264V2": True})
            if self.args.siren:
                fn.setdefault("OtherFunction", {}).update({"SupportAlarmVoiceTips": True, "SupportAlarmVoiceTipsType": True,
                                                           "SupportAlarmVoiceTipInterval": True,
                                                           "SupportAlarmLinkLight": True})
            self.send(1361, {"Name": name, "Ret": 100, "SessionID": sid, "SystemFunction": fn})
        elif name in ("EncodeCapability", "Camera"):
            ret, cap = CAMSET[0].get(name)
            ans = {"Name": name, "Ret": ret, "SessionID": sid}
            if cap is not None:
                ans[name] = cap
            self.send(1361, ans)
        elif name == "Encode264ability" and CAMSET[0].kind == "xm":
            self.send(1361, {"Name": name, "Ret": 100, "SessionID": sid, name: {
                "uIntel264": ["0x00000001", "0x00000001"], "uIntel264Plus": ["0x00000001", "0x00000000"]}})
        elif name == "BlindCapability" and CAMSET[0].kind == "xm":
            self.send(1361, {"Name": name, "Ret": 100, "SessionID": sid, name: {"BlindCoverNum": 4}})
        elif name == "ROIRuleLimitAbility" and CAMSET[0].dual:
            self.send(1361, {"Name": name, "Ret": 100, "SessionID": sid, name: {"RegionNum": 3}})
        elif name == "TalkAudioFormat":
            enc = "G711_ULAW" if self.args.talk_codec == "ulaw" else "G711_ALAW"
            self.send(1361, {"Name": name, "Ret": 100, "SessionID": sid, "TalkAudioFormat": {"TalkAudio": [
                {"BitRate": 64, "EncodeType": enc, "SampleBit": 8, "SampleRate": 8000}]}})
        else:
            self.send(1361, {"Name": name, "Ret": 607, "SessionID": sid})

    def run(self):
        try:
            while True:
                raw = self.recv_exact(20)
                head, ver, sess, seq, msgid, length = HDR.unpack(raw)
                hdr_ch, hdr_stream = raw[12], raw[13]
                body = self.recv_exact(length)
                if self.mute_at and time.time() >= self.mute_at:
                    continue
                if msgid == 1432 and self.talk(msgid, {}, body):
                    continue
                req = json.loads(body.rstrip(b"\x00\x0a") or b"{}")
                if self.talk(msgid, req, body):
                    continue
                if msgid in (1020, 1040, 1042, 1360) and self.args.camset_delay:
                    time.sleep(self.args.camset_delay / 1000.0)
                if msgid == 1000 and self.args.chatty:
                    while True:
                        self.send(1007, {"Ret": 100, "Name": "KeepAlive"})
                        time.sleep(0.2)
                if msgid == 1000:
                    if self.args.ai_stock:
                        with SESSIONS_LOCK:
                            first = not SESSIONS
                            SESSIONS[self.session] = self
                        if self.args.ai_stock_slow and not first:
                            print("netip_server: a slow login", flush=True)
                            time.sleep(self.args.ai_stock_slow)
                    ok = req.get("UserName") == self.args.user and req.get("PassWord") == sofia(self.args.password)
                    self.send(1001, {"Ret": 100, "SessionID": "0x%08X" % self.session,
                                     "AliveInterval": self.args.alive, "DeviceType ": "IPC"} if ok else {"Ret": 203})
                    if not ok:
                        return
                elif msgid == 1450 and req.get("Name") == "OPTimeSetting":
                    print("netip_server: clock set: %s" % req.get("OPTimeSetting"), flush=True)
                    self.send(1451, {"Name": "OPTimeSetting", "Ret": 100, "SessionID": "0x%08X" % self.session})
                elif msgid == 1450 and req.get("Name") == "OPMachine":
                    print("netip_server: machine: %s" % (req.get("OPMachine") or {}).get("Action"), flush=True)
                    self.send(1451, {"Name": "OPMachine", "Ret": 100, "SessionID": "0x%08X" % self.session})
                    time.sleep(0.5)             # and it restarts
                    return
                elif msgid == 1450 and req.get("Name") == "OPDefaultConfig":
                    what = req.get("OPDefaultConfig") or {}
                    print("netip_server: defaults: %s" % json.dumps(what, sort_keys=True), flush=True)
                    if what.get("CameraPARAM") and what.get("Encode"):
                        CAMSET[0].defaults()
                    self.send(1451, {"Name": "OPDefaultConfig", "Ret": 603 if self.args.defaults_restart else 100,
                                     "SessionID": "0x%08X" % self.session})
                elif msgid == 1042 and req.get("Name") == "Ability.VoiceTipType" and self.args.siren:
                    self.send(1043, {"Name": "Ability.VoiceTipType", "Ret": 100, "SessionID": "0x%08X" % self.session,
                                     "Ability.VoiceTipType": {"VoiceTip": [
                                         {"VoiceEnum": 520, "VoiceText": "Alert area,please leave "},
                                         {"VoiceEnum": 529, "VoiceText": "Howling alarm"}]}})
                elif msgid == 1020:
                    self.send(1021, {"Name": "SystemInfo", "Ret": 100, "SessionID": "0x%08X" % self.session,
                                     "SystemInfo": MAINT[0].info()})
                elif msgid == 1452:
                    self.send(1453, {"Name": "OPTimeQuery", "Ret": 100, "SessionID": "0x%08X" % self.session,
                                     "OPTimeQuery": time.strftime("%Y-%m-%d %H:%M:%S")})
                elif msgid == 1442:
                    self.send(1443, {"Name": "OPLogQuery", "Ret": 100, "SessionID": "0x%08X" % self.session,
                                     "OPLogQuery": MAINT[0].log(req.get("OPLogQuery") or {})})
                elif msgid == 2016:
                    if self.args.update == "silent":
                        continue
                    self.send(2017, dict(MAINT[0].version(), Name="OPVersionRep"))
                elif msgid == 1006:
                    self.send(1007, {"Ret": 100, "SessionID": "0x%08X" % self.session})
                elif msgid == 1048 and not self.args.no_title:
                    t = self.args.title
                    titles = [{"Name": t, "SetOSD": True}] if self.args.title_objects else [t]
                    self.send(1049, {"Name": "ChannelTitle", "ChannelTitle": titles, "Ret": 100,
                                     "SessionID": "0x%08X" % self.session})
                elif msgid == 1413:
                    claim = (req.get("OPMonitor") or {}).get("Parameter") or {}
                    if str(claim.get("StreamType", "")).lower().startswith("extra"):
                        self.sub_claimed = True
                    if self.sub and str(claim.get("StreamType", "")).lower().startswith("extra"):
                        self.aus, self.h265 = self.sub
                        self.fps = self.args.sub_fps
                    self.send(1414, {"Ret": 100, "SessionID": "0x%08X" % self.session})
                elif msgid == 1400:
                    if self.args.no_ptz:
                        self.send(1401, {"Ret": 607, "SessionID": "0x%08X" % self.session})
                    else:
                        self.head.command("%s:%d" % self.s.getpeername(), req)
                        self.send(1401, {"Ret": 100, "SessionID": "0x%08X" % self.session})
                elif msgid == 1410 and not self.streaming:
                    self.streaming = True
                    threading.Thread(target=self.stream, daemon=True).start()
                elif msgid == 1560:
                    self.snapshot(req)
                elif msgid == 1562:
                    print("netip_server: keyframe asked ch%d stream %d (%s)" % (
                        hdr_ch, hdr_stream, self.args.iframe_req), flush=True)
                    if self.args.iframe_req == "answer":
                        self.force_key = True
                    if self.args.iframe_req != "ignore":
                        self.send(1563, {"Name": "OPForceIframe", "Ret": 100 if self.args.iframe_req == "answer"
                                         else 101, "SessionID": "0x%08X" % self.session})
                elif msgid == 1360 and req.get("Name") in ("SystemFunction", "TalkAudioFormat", "EncodeCapability", "Camera",
                                                              "Encode264ability", "BlindCapability",
                                                              "ROIRuleLimitAbility"):
                    self.ability(req)
                elif msgid == 1042 and req.get("Name", "").startswith("Detect."):
                    name = req.get("Name")
                    ret, value = DETECT[0].get(name)
                    ans = {"Name": name, "Ret": ret, "SessionID": "0x%08X" % self.session}
                    if value is not None:
                        ans[name] = value
                    self.send(msgid + 1, ans)
                elif msgid == 1042 and req.get("Name") == "NetWork.NetCommon":
                    self.send(1043, {"Name": "NetWork.NetCommon", "Ret": 100, "SessionID": "0x%08X" % self.session,
                                     "NetWork.NetCommon": {"MAC": "02:00:5e:00:53:01", "HostIP": "0x0A0200C0"}})
                elif msgid == 1042 and req.get("Name") in CamSet.NAMES:
                    name = req.get("Name")
                    ret, value = CAMSET[0].get(name)
                    ans = {"Name": name, "Ret": ret, "SessionID": "0x%08X" % self.session}
                    if value is not None:
                        ans[name] = value
                    self.send(msgid + 1, ans)
                elif msgid == 1040 and req.get("Name") in CamSet.NAMES:
                    name = req.get("Name")
                    ret = CAMSET[0].set("%s:%d" % self.s.getpeername(), name, req.get(name))
                    self.send(1041, {"Name": name, "Ret": ret, "SessionID": "0x%08X" % self.session})
                elif msgid == 1040 and req.get("Name", "").startswith("Detect."):
                    name = req.get("Name")
                    ret = DETECT[0].set("%s:%d" % self.s.getpeername(), name, req.get(name))
                    self.send(1041, {"Name": name, "Ret": ret, "SessionID": "0x%08X" % self.session})
                elif msgid == 2060:
                    sub = req.get("OPIntelAnalysePushImg") or {}
                    intel, opr = sub.get("IntelType", ""), sub.get("Opr", "")
                    if not self.args.ai:
                        continue                # a camera without it: no answer, as old firmwares
                    if self.args.ai_stock and self.streaming:
                        print("netip_server: AI subscription %s %s among the video: not answered (stock)" % (
                            intel, opr), flush=True)
                        continue
                    ok = self.args.ai == "all" or intel in self.args.ai.split(",")
                    if self.args.ai_two and (sub.get("ImgTypeMsk") or 0) > 3:
                        ok = False
                    print("netip_server: AI subscription %s %s mask %s -> %s" % (
                        intel, opr, sub.get("ImgTypeMsk"), 100 if ok else 607), flush=True)
                    self.send(2061, {"Name": "OPIntelAnalysePushImg", "Ret": 100 if ok else 607,
                                     "SessionID": "0x%08X" % self.session})
                    if ok and opr == "Start":
                        self.ai.add(intel)
                        with CLIENTS_LOCK:
                            CLIENTS.add(self)
                    elif opr == "Stop":
                        self.ai.discard(intel)
                elif msgid == 2062 and self.args.ai_stock:
                    with SESSIONS_LOCK:
                        owner = SESSIONS.get(sess)
                    claim = (req.get("OPIntelAnalysePushImg") or {}).get("Opr")
                    ok = owner is not None and claim == "Claim"
                    print("netip_server: AI push claim for session 0x%08X -> %s" % (sess, 100 if ok else 103),
                          flush=True)
                    self.session = sess
                    self.send(2063, {"Name": "", "Ret": 100 if ok else 103, "SessionID": "0x%08X" % sess})
                    if ok:
                        owner.claimer = self
                        self.send(2066, b"", raw=True)
                        which, _, after = self.args.ai_stock_mute.partition(":")
                        if which:
                            (self if which == "claim" else owner).mute_at = time.time() + float(after)
                        if self.args.ai_stock_beat:
                            threading.Thread(target=self.beat, daemon=True).start()
                        if self.args.ai_stock_drop and not DROPPED[1]:
                            DROPPED[1] = True
                            threading.Thread(target=owner.drop_after_claim, daemon=True).start()
                elif msgid == 2062:
                    print("netip_server: AI push claim (not known here): not answered", flush=True)
                elif msgid == 1500:
                    print("netip_server: alarm subscription", flush=True)
                    if self.args.alarm_refuse:
                        self.send(1501, {"Name": "", "Ret": 103, "SessionID": "0x%08X" % self.session})
                        continue
                    self.send(1501, {"Name": "", "Ret": 100, "SessionID": "0x%08X" % self.session})
                    self.alarms = True
                    with CLIENTS_LOCK:
                        CLIENTS.add(self)
                    if self.args.alarm_script:
                        threading.Thread(target=self.alarm_script, daemon=True).start()
                    if self.args.drop_after and not DROPPED[0]:
                        DROPPED[0] = True
                        threading.Thread(target=self.drop_later, daemon=True).start()
        except (ConnectionError, OSError, ValueError):
            pass
        finally:
            with TALK_LOCK:
                if TALKER[0] is self:
                    TALKER[0] = None
                    SPEAKER[0].stop("hung up")
            self.streaming = False
            self.alarms = False
            with SESSIONS_LOCK:
                if SESSIONS.get(self.session) is self:
                    del SESSIONS[self.session]
                for c in SESSIONS.values():
                    if c.claimer is self:
                        c.claimer = None
            if self.claimer is not None:
                try:
                    self.claimer.s.shutdown(socket.SHUT_RDWR)   # the session's end ends its claim
                except OSError:
                    pass
            with CLIENTS_LOCK:
                CLIENTS.discard(self)
            self.s.close()


def alarm_ctl(port):
    """Each datagram "Event Status [Channel]" to every subscribed client."""
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind(("127.0.0.1", port))
    while True:
        words = u.recv(256).decode(errors="replace").split()
        if len(words) < 2:
            continue
        channel = int(words[2]) if len(words) > 2 else 0
        with CLIENTS_LOCK:
            targets = list(CLIENTS)
        for c in targets:
            c.alarm(words[0], words[1], channel)


def ai_ctl(port):
    """Each datagram "KIND key=value ..." pushed to the clients that asked for KIND."""
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind(("127.0.0.1", port))
    while True:
        words = u.recv(512).decode(errors="replace").split()
        if not words:
            continue
        opts = dict(w.split("=", 1) for w in words[1:] if "=" in w)
        with CLIENTS_LOCK:
            targets = list(CLIENTS)
        for c in targets:
            c.ai_push(words[0], opts)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--port", type=int, default=34567)
    ap.add_argument("--user", default="admin")
    ap.add_argument("--password", default="")
    ap.add_argument("--fps", type=int, default=25)
    ap.add_argument("--width", type=int, default=640)
    ap.add_argument("--height", type=int, default=360)
    ap.add_argument("--chatty", action="store_true")
    ap.add_argument("--stall", action="store_true")
    ap.add_argument("--sub-stall", action="store_true", help="--stall for the sub-stream only")
    ap.add_argument("--video-frames", type=int, default=0)
    ap.add_argument("--title", default="")
    ap.add_argument("--title-objects", action="store_true")
    ap.add_argument("--no-title", action="store_true")
    ap.add_argument("--ptz-log", help="append each PTZ command (JSON lines)")
    ap.add_argument("--no-ptz", action="store_true", help="answer PTZ with Ret 607")
    ap.add_argument("--alarm-script", default="")
    ap.add_argument("--alarm-ctl", type=int, default=0)
    ap.add_argument("--alarm-refuse", action="store_true")
    ap.add_argument("--drop-after", type=float, default=0)
    ap.add_argument("--audio", default="", choices=["", "pcma", "pcmu", "aac", "opus"])
    ap.add_argument("--audio-rate", type=int, default=8000)
    ap.add_argument("--audio-code", type=int, default=-1)
    ap.add_argument("--talk-wav", default="")
    ap.add_argument("--talk-log", default="")
    ap.add_argument("--talk-codec", default="alaw", choices=["alaw", "ulaw"])
    ap.add_argument("--no-talk", action="store_true")
    ap.add_argument("--snapshot", default="")
    ap.add_argument("--snap-mode", default="one", choices=["one", "split", "framed", "refuse", "silent"])
    ap.add_argument("--sub-file", default="")
    ap.add_argument("--sub-fps", type=int, default=25)
    ap.add_argument("--detect", default="xm", choices=["xm", "motion", "none", "denied"],
                    help="denied: OpenIPC's without a detector, Detect.* answered and AlarmFunction false")
    ap.add_argument("--detect-log", default="")
    ap.add_argument("--detect-stubborn", action="store_true")
    ap.add_argument("--camset", default="xm", choices=["xm", "encode", "none"])
    ap.add_argument("--camset-log", default="")
    ap.add_argument("--camset-stubborn", action="store_true")
    ap.add_argument("--camset-refuse", default="")
    ap.add_argument("--camset-dual", action="store_true")
    ap.add_argument("--siren", action="store_true", help="it has a siren and a warning light")
    ap.add_argument("--defaults-restart", action="store_true", help="its defaults are in force after a restart (603)")
    ap.add_argument("--camset-delay", type=int, default=0)
    ap.add_argument("--update", default="none", choices=("none", "newer", "no", "silent"))
    ap.add_argument("--clip-h265", default="")
    ap.add_argument("--clip-d1", default="")
    ap.add_argument("--ai", default="", help="IntelTypes accepted (comma-separated, or all)")
    ap.add_argument("--ai-ctl", type=int, default=0)
    ap.add_argument("--ai-msgid", type=int, default=2062)
    ap.add_argument("--ai-split", type=int, default=0)
    ap.add_argument("--ai-two", action="store_true", help="an ImgTypeMsk above 3 refused (607)")
    ap.add_argument("--ai-stock-drop", type=float, default=0)
    ap.add_argument("--ai-stock-beat", type=float, default=0)
    ap.add_argument("--ai-stock-mute", default="", metavar="WHICH:S")
    ap.add_argument("--alive", type=int, default=20, help="the login's AliveInterval")
    ap.add_argument("--ai-stock-slow", type=float, default=0, help="seconds each login after the first takes")
    ap.add_argument("--ai-stock", action="store_true", help="XM firmware's AI push: a session's pushes claimed (2062)")
    ap.add_argument("--gop", type=int, default=0, help="frames between I-frames, at least")
    ap.add_argument("--clock-skew", type=int, default=0, help="seconds the camera's clock is off (its AI pushes' Time)")
    ap.add_argument("--mid-gop", action="store_true", help="start each stream halfway into the file")
    ap.add_argument("--iframe-req", default="answer", choices=["answer", "ignore", "refuse"])
    args = ap.parse_args()
    global CLOCK_SKEW
    CLOCK_SKEW = args.clock_skew
    SPEAKER[0] = Speaker(args.talk_wav, args.talk_log)
    DETECT[0] = Detect(args.detect, args.detect_log, args.detect_stubborn)
    CAMSET[0] = CamSet(args)
    MAINT[0] = Maint(args)
    if args.clip_h265:
        CLIPS["h265"] = (access_units(open(args.clip_h265, "rb").read(), True), True, 640, 360)
    if args.clip_d1:
        CLIPS["d1"] = (access_units(open(args.clip_d1, "rb").read(), False), False, 704, 576)
    snap = args.snapshot or os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "snapshot_640x360.jpg")
    SNAPSHOT[0] = open(snap, "rb").read()
    h265 = args.file.endswith((".h265", ".hevc", ".265"))
    aus = access_units(open(args.file, "rb").read(), h265)
    if not aus:
        sys.exit("no frames in " + args.file)
    sub = None
    if args.sub_file:
        sub_h265 = args.sub_file.endswith((".h265", ".hevc", ".265"))
        sub = (access_units(open(args.sub_file, "rb").read(), sub_h265), sub_h265)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", args.port))
    srv.listen(8)
    if args.alarm_ctl:
        threading.Thread(target=alarm_ctl, args=(args.alarm_ctl,), daemon=True).start()
    if args.ai_ctl:
        threading.Thread(target=ai_ctl, args=(args.ai_ctl,), daemon=True).start()
    print("netip_server: %d frames on :%d" % (len(aus), args.port), flush=True)
    head = Head(args.ptz_log)
    while True:
        c, _ = srv.accept()
        Client(c, args, aus, h265, head, sub).start()


if __name__ == "__main__":
    main()
