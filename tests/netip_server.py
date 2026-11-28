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
                    [--audio pcma|pcmu|aac|opus] [--audio-rate 8000] [--audio-code N]

Audio: --audio interleaves 0x1FA frames with the video, as XM cameras do
(u8 codec 14 G.711A / 10 G.711U / 26 AAC in ADTS / 0x30 Opus, vigil's own;
u8 rate code 2 = 8000, 4 = 16000, 9 = 48000; u16 length): a 1 kHz tone
for G.711, tests/data/tone_16k.aac and tone_48k.opus otherwise.
--audio-code sends another codec byte (a codec vigil does not take).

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
import socket
import struct
import sys
import threading
import time

HDR = struct.Struct("<BB2xII2xHI")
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


CLIENTS = set()
CLIENTS_LOCK = threading.Lock()
DROPPED = [False]


def alarm_body(session, event, status, channel):
    info = {"Channel": channel, "Event": event,
            "StartTime": time.strftime("%Y-%m-%d %H:%M:%S")}
    if status != "-":
        info["Status"] = status
    return {"AlarmInfo": info, "Name": "AlarmInfo", "SessionID": "0x%08X" % session}


class Client(threading.Thread):
    def __init__(self, sock, args, aus, h265):
        super().__init__(daemon=True)
        self.s, self.args, self.aus, self.h265 = sock, args, aus, h265
        self.session, self.streaming = 0x1234ABCD, False
        self.alarms = False
        self.lock = threading.Lock()

    def alarm(self, event, status, channel=0):
        if not self.alarms:
            return
        try:
            self.send(1504, alarm_body(self.session, event, status, channel))
            print("netip_server: alarm %s %s ch%d sent" % (event, status, channel), flush=True)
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

    def stream(self):
        fps = self.args.fps
        w, h = self.args.width // 8, self.args.height // 8
        codec = (3 if self.h265 else 2) | (w >> 8 & 3) << 4 | (h >> 8 & 3) << 6
        if self.args.stall:
            with self.lock:
                self.s.sendall(HDR.pack(0xFF, 1, self.session, 0, 1412, 1000) + b"\0" * 10)
            while self.streaming:
                time.sleep(0.5)
            return
        t_next = time.monotonic()
        sent = 0
        audio = Audio(self.args) if self.args.audio else None
        while self.streaming:
            for key, au in self.aus:
                if not self.streaming:
                    return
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

    def run(self):
        try:
            while True:
                head, ver, sess, seq, msgid, length = HDR.unpack(self.recv_exact(20))
                body = self.recv_exact(length)
                req = json.loads(body.rstrip(b"\x00\x0a") or b"{}")
                if msgid == 1000 and self.args.chatty:
                    while True:
                        self.send(1007, {"Ret": 100, "Name": "KeepAlive"})
                        time.sleep(0.2)
                if msgid == 1000:
                    ok = req.get("UserName") == self.args.user and req.get("PassWord") == sofia(self.args.password)
                    self.send(1001, {"Ret": 100, "SessionID": "0x%08X" % self.session,
                                     "AliveInterval": 20, "DeviceType ": "IPC"} if ok else {"Ret": 203})
                    if not ok:
                        return
                elif msgid == 1006:
                    self.send(1007, {"Ret": 100, "SessionID": "0x%08X" % self.session})
                elif msgid == 1048 and not self.args.no_title:
                    t = self.args.title
                    titles = [{"Name": t, "SetOSD": True}] if self.args.title_objects else [t]
                    self.send(1049, {"Name": "ChannelTitle", "ChannelTitle": titles, "Ret": 100,
                                     "SessionID": "0x%08X" % self.session})
                elif msgid == 1413:
                    self.send(1414, {"Ret": 100, "SessionID": "0x%08X" % self.session})
                elif msgid == 1410 and not self.streaming:
                    self.streaming = True
                    threading.Thread(target=self.stream, daemon=True).start()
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
            self.streaming = False
            self.alarms = False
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
    ap.add_argument("--video-frames", type=int, default=0)
    ap.add_argument("--title", default="")
    ap.add_argument("--title-objects", action="store_true")
    ap.add_argument("--no-title", action="store_true")
    ap.add_argument("--alarm-script", default="")
    ap.add_argument("--alarm-ctl", type=int, default=0)
    ap.add_argument("--alarm-refuse", action="store_true")
    ap.add_argument("--drop-after", type=float, default=0)
    ap.add_argument("--audio", default="", choices=["", "pcma", "pcmu", "aac", "opus"])
    ap.add_argument("--audio-rate", type=int, default=8000)
    ap.add_argument("--audio-code", type=int, default=-1)
    args = ap.parse_args()
    h265 = args.file.endswith((".h265", ".hevc", ".265"))
    aus = access_units(open(args.file, "rb").read(), h265)
    if not aus:
        sys.exit("no frames in " + args.file)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", args.port))
    srv.listen(8)
    if args.alarm_ctl:
        threading.Thread(target=alarm_ctl, args=(args.alarm_ctl,), daemon=True).start()
    print("netip_server: %d frames on :%d" % (len(aus), args.port), flush=True)
    while True:
        c, _ = srv.accept()
        Client(c, args, aus, h265).start()


if __name__ == "__main__":
    main()
