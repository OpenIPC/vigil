#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Sound for the fake cameras (fake_rtsp.py, netip_server.py): G.711
encoding and decoding, a tone, ADTS and Ogg Opus files split into frames,
and the talk a camera's speaker receives kept as a WAV file."""
import json
import math
import struct
import threading
import time
import wave


def alaw(s):
    """16-bit sample -> G.711 A-law (ITU-T G.711)."""
    sign = 0x80 if s >= 0 else 0
    s = min(abs(s), 32767) >> 3
    if s < 32:
        v = s >> 1
    else:
        seg = s.bit_length() - 5
        v = seg << 4 | ((s >> seg) & 0x0F)
    return (v | sign) ^ 0x55


def ulaw(s):
    """16-bit sample -> G.711 mu-law."""
    sign = 0x80 if s < 0 else 0
    s = min(abs(s), 32635) + 0x84
    seg = s.bit_length() - 8
    v = (seg << 4) | ((s >> (seg + 3)) & 0x0F)
    return ~(sign | v) & 0xFF


def alaw_dec(v):
    """G.711 A-law -> 16-bit sample."""
    v ^= 0x55
    t = (v & 0x0F) << 4
    seg = (v & 0x70) >> 4
    t = t + 8 if seg == 0 else t + 0x108 if seg == 1 else (t + 0x108) << (seg - 1)
    return t if v & 0x80 else -t


def ulaw_dec(v):
    """G.711 mu-law -> 16-bit sample."""
    v = ~v & 0xFF
    t = (((v & 0x0F) << 3) + 0x84) << ((v & 0x70) >> 4)
    return 0x84 - t if v & 0x80 else t - 0x84


class Speaker:
    """A camera's speaker: the talk it receives (G.711 at 8 kHz), every
    session after the other in one WAV file (16-bit mono), rewritten at
    each session's end, and a JSON line a session in `log`."""
    def __init__(self, wav, log):
        self.wav, self.log = wav, log
        self.lock = threading.Lock()
        self.pcm = bytearray()
        self.session = None

    def start(self, peer, how):
        with self.lock:
            self.session = {"peer": peer, "how": how, "start": round(time.time(), 3), "bytes": 0, "frames": 0,
                            "codecs": []}
        self._line(dict(self.session, event="start"))

    def audio(self, codec, data):
        dec = alaw_dec if codec in ("pcma", 14) else ulaw_dec
        with self.lock:
            if self.session is None:
                return
            self.pcm += struct.pack("<%dh" % len(data), *[dec(b) for b in data])
            self.session["bytes"] += len(data)
            self.session["frames"] += 1
            if codec not in self.session["codecs"]:
                self.session["codecs"].append(codec)

    def stop(self, why="stop"):
        with self.lock:
            s, self.session = self.session, None
            if s is None:
                return
            s.update(event="stop", why=why, end=round(time.time(), 3))
            if self.wav:
                w = wave.open(self.wav, "wb")
                w.setnchannels(1)
                w.setsampwidth(2)
                w.setframerate(8000)
                w.writeframes(bytes(self.pcm))
                w.close()
        self._line(s)

    def _line(self, d):
        print("fake camera: talk %s" % json.dumps(d), flush=True)
        if self.log:
            with open(self.log, "a") as f:
                f.write(json.dumps(d) + "\n")


def adts_frames(data):
    """ADTS file -> (AudioSpecificConfig, rate, channels, [raw AUs])."""
    out, i, asc, rate, ch = [], 0, None, 0, 1
    rates = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350]
    while i + 7 <= len(data):
        if data[i] != 0xFF or (data[i + 1] & 0xF6) != 0xF0:
            raise ValueError("not ADTS at %d" % i)
        prot_absent = data[i + 1] & 1
        prof = data[i + 2] >> 6
        fi = (data[i + 2] >> 2) & 15
        ch = (data[i + 2] & 1) << 2 | data[i + 3] >> 6
        fl = (data[i + 3] & 3) << 11 | data[i + 4] << 3 | data[i + 5] >> 5
        hl = 7 if prot_absent else 9
        out.append(data[i + hl:i + fl])
        i += fl
        aot = prof + 1
        asc = bytes([(aot << 3) | (fi >> 1), ((fi & 1) << 7) | (ch << 3)])
        rate = rates[fi]
    return asc, rate, ch, out


def ogg_opus_packets(data):
    """Ogg Opus file -> (channels, [packets]) (headers skipped)."""
    pkts, cur, i = [], b"", 0
    while i + 27 <= len(data):
        if data[i:i + 4] != b"OggS":
            raise ValueError("not Ogg at %d" % i)
        nseg = data[i + 26]
        lace = data[i + 27:i + 27 + nseg]
        p = i + 27 + nseg
        for n in lace:
            cur += data[p:p + n]
            p += n
            if n < 255:
                pkts.append(cur)
                cur = b""
        i = p
    head = pkts[0]
    if not head.startswith(b"OpusHead"):
        raise ValueError("no OpusHead")
    return head[9], [x for x in pkts[2:] if x]


def opus_samples(p):
    c = p[0] >> 3
    per = [480, 960, 1920, 2880][c & 3] if c < 12 else ([480, 960][c & 1] if c < 16 else [120, 240, 480, 960][c & 3])
    n = p[0] & 3
    return per * (1 if n == 0 else 2 if n < 3 else p[1] & 0x3F)


def tone_frames(codec, rate, hz=1000, ms=20):
    """One second of a sine as G.711 frames of `ms` each (a whole number of
    periods, so it loops cleanly)."""
    enc = alaw if codec == "pcma" else ulaw
    n = rate * ms // 1000
    return [bytes(enc(int(12000 * math.sin(2 * math.pi * hz * (k * n + j) / rate))) for j in range(n))
            for k in range(1000 // ms)]


def load(codec, rate, aac_file, opus_file, hz=1000):
    """(frames, samples per frame, rate, channels, AAC config or None)."""
    if codec in ("pcma", "pcmu"):
        f = tone_frames(codec, rate, hz)
        return f, [len(x) for x in f], rate, 1, None
    if codec == "aac":
        asc, r, ch, f = adts_frames(open(aac_file, "rb").read())
        return f, [1024] * len(f), r, ch, asc
    if codec == "opus":
        ch, f = ogg_opus_packets(open(opus_file, "rb").read())
        return f, [opus_samples(p) for p in f], 48000, ch, None
    return [], [], rate, 1, None
