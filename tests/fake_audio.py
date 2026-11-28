#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Sound for the fake cameras (fake_rtsp.py, netip_server.py): G.711
encoding, a tone, ADTS and Ogg Opus files split into frames."""
import math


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
